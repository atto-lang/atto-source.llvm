#!/usr/bin/env python3
"""Production AttoLang -> LLVM StoreInst provenance -> Clang guest gate.

This checks one bounded straight-line moved-field restoration, not full
typed-MIR CFG, optimization ownership semantics, or LoanId completeness.
"""
import argparse
import json
from pathlib import Path
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parent / "fixtures"
POSITIVE = ROOT / "atto-reinitialize-checked-store-positive.atto"
CONTROL = ROOT / "atto-reinitialize-ordinary-write-control.atto"
NEGATIVE = ROOT / "atto-reinitialize-use-after-move-reject.atto"
REINIT_TAG = b"!atto.ownership.reinitialize.source.v1"


def run(argv):
    return subprocess.run(argv, stdin=subprocess.DEVNULL, capture_output=True,
                          check=False, timeout=60)


def require(ok, reason):
    if not ok:
        raise RuntimeError(reason)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--compiler", required=True, type=Path)
    parser.add_argument("--clang", required=True, type=Path)
    options = parser.parse_args()
    require(options.compiler.is_file() and options.clang.is_file(),
            "real compiler and clang tools required")
    for path in (POSITIVE, CONTROL, NEGATIVE):
        require(path.is_file(), "missing AttoLang source fixture: " + path.name)

    with tempfile.TemporaryDirectory(prefix="atto-reinit-guest-") as scratch:
        directory = Path(scratch)
        for tag, path, has_reinit in (
            ("checked_reinit", POSITIVE, True),
            ("ordinary_write", CONTROL, False),
        ):
            trace = run([str(options.compiler), "--experimental-scalar-place-trace", str(path)])
            require(trace.returncode == 0 and trace.stdout and not trace.stderr,
                    f"{tag} source trace failed: {trace.stderr[:1000]!r}")
            report = json.loads(trace.stdout)
            require(set(report) == {"version", "evidence", "unit", "routine", "places", "steps"} and
                    report["version"] == "atto-scalar-place-trace-v1-experimental" and
                    report["evidence"] == "SOURCE_VALIDITY_ONLY",
                    f"{tag} source trace profile mismatch")
            expected = [
                ("initialize", "pair.left"), ("initialize", "pair.right"),
                *(([("move_out", "pair.left"), ("initialize", "former"),
                    ("read", "former"), ("reinitialize", "pair.left")]) if has_reinit
                  else [("write_owned", "pair.left")]),
                ("read", "pair.left"), ("read", "pair.right"),
            ]
            require([(step["op"], step["place"]) for step in report["steps"]] == expected,
                    f"{tag} source trace operation inventory mismatch")
            require(all((step["write"] is not None) == (step["op"] == "reinitialize")
                        for step in report["steps"]),
                    f"{tag} source trace write identity mismatch")
            produced = run([str(options.compiler), str(path)])
            require(produced.returncode == 0 and produced.stdout,
                    f"{tag} real compiler failed: {produced.stderr[:1000]!r}")
            tagged = REINIT_TAG in produced.stdout
            require(tagged == has_reinit,
                    f"{tag} physical LLVM StoreInst provenance tag mismatch")
            ll = directory / f"{tag}.ll"
            exe = directory / tag
            ll.write_bytes(produced.stdout)
            linked = run([str(options.clang), "-O2", "-x", "ir",
                          str(ll), "-o", str(exe)])
            require(linked.returncode == 0,
                    f"{tag} LLVM/Clang link failed: {linked.stderr[:1000]!r}")
            observed = run([str(exe)])
            require(observed.returncode == 42 and
                    observed.stdout == b"" and observed.stderr == b"",
                    f"{tag} native executable behavior mismatch")

        # Preserve historical fixture bytes; qualify the preferred take!
        # spelling on the same source and the same compiler path.
        canonical = directory / "canonical-take.atto"
        canonical.write_text(POSITIVE.read_text(encoding="utf-8").replace("rt take ", "take! "),
                             encoding="utf-8")
        exported = run([str(options.compiler), "--experimental-scalar-place-trace", str(canonical)])
        require(exported.returncode == 0 and exported.stdout,
                f"canonical take! trace failed: {exported.stderr[:1000]!r}")
        canonical_report = json.loads(exported.stdout)
        require([(s["op"], s["place"]) for s in canonical_report["steps"]] == [
            ("initialize", "pair.left"), ("initialize", "pair.right"),
            ("move_out", "pair.left"), ("initialize", "former"),
            ("read", "former"), ("reinitialize", "pair.left"),
            ("read", "pair.left"), ("read", "pair.right"),
        ], "canonical take! changed ownership effects")
        canonical_ir = run([str(options.compiler), str(canonical)])
        require(canonical_ir.returncode == 0 and REINIT_TAG in canonical_ir.stdout,
                "canonical take! failed native checked reinitialization")
        canonical_ll = directory / "canonical-take.ll"
        canonical_exe = directory / "canonical-take"
        canonical_ll.write_bytes(canonical_ir.stdout)
        require(run([str(options.clang), "-O2", "-x", "ir", str(canonical_ll),
                     "-o", str(canonical_exe)]).returncode == 0,
                "canonical take! native link failed")
        canonical_run = run([str(canonical_exe)])
        require(canonical_run.returncode == 42 and not canonical_run.stdout and not canonical_run.stderr,
                "canonical take! native behavior differs")
        canonical_bad = directory / "canonical-take-invalid.atto"
        canonical_bad.write_text(NEGATIVE.read_text(encoding="utf-8").replace("rt take ", "take! "),
                                 encoding="utf-8")
        rejected = run([str(options.compiler), str(canonical_bad)])
        require(rejected.returncode != 0 and not rejected.stdout and
                (b"ownership violation" in rejected.stderr or b"use-after-move" in rejected.stderr
                 or b"moved class field" in rejected.stderr),
                "canonical take! did not reject use after move")
        # The spelling change does not authorize unsupported shared layouts.
        share_source = """define class Parcel as
  pub let int value = 3;
end
pub fnc main(): int {
  let mut Parcel b = new Parcel();
  return share! b;
}
"""
        for label, source in (("canonical-share", share_source),
                              ("legacy-share", share_source.replace("share! ", "rt share "))):
            share_path = directory / (label + ".atto")
            share_path.write_text(source, encoding="utf-8")
            denied = run([str(options.compiler), str(share_path)])
            require(denied.returncode != 0 and not denied.stdout,
                    f"{label} unexpectedly admitted an unsupported class share")
        invalid_trace = run([str(options.compiler), "--experimental-scalar-place-trace", str(NEGATIVE)])
        require(invalid_trace.returncode != 0 and not invalid_trace.stdout,
                "invalid source published scalar-place trace")
        incompatible = run([str(options.compiler), "--experimental-scalar-place-trace",
                            "--tree-shake", str(POSITIVE)])
        require(incompatible.returncode != 0 and not incompatible.stdout,
                "metadata-only mode admitted incompatible codegen option")
        invalid = run([str(options.compiler), str(NEGATIVE)])
        require(invalid.returncode != 0 and invalid.stdout == b"" and
                (b"ownership violation" in invalid.stderr or
                 b"use-after-move" in invalid.stderr or
                 b"moved class field" in invalid.stderr),
                "unrestored moved field source not rejected by real compiler")
    print("ATTO_LLVM_SOURCE_CHECKED_REINITIALIZE=3_GUESTS_WITH_CANONICAL_OWNERSHIP_ADMISSION_EXECUTED")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, RuntimeError, subprocess.SubprocessError) as error:
        print("SOURCE CHECKED REINITIALIZE GUEST FAILED: " + str(error),
              file=sys.stderr)
        raise SystemExit(1)
