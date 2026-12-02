#!/usr/bin/env python3
"""Exact shared source corpus through native C++ LLVM codegen and link."""
import hashlib
import json
import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent
CORPUS = ROOT / "fixtures/conditional-return-boundaries-v1.json"
BLOB = "9ddd5f69103409c0155b7fdaf0276c7c3eda0b08"

def require(condition, message):
    if not condition:
        raise RuntimeError(message)

def run(args, timeout=30):
    return subprocess.run([str(x) for x in args], capture_output=True, timeout=timeout)

def main():
    compiler = pathlib.Path(sys.argv[1]).resolve(strict=True)
    clang = sys.argv[2]
    raw = CORPUS.read_bytes()
    digest = hashlib.sha1(f"blob {len(raw)}\0".encode("ascii") + raw).hexdigest()
    require(digest == BLOB, "canonical corpus mismatch")
    document = json.loads(raw)
    cases = document["cases"]
    require(document["schemaVersion"] == 1 and document["feature"] == "conditional-return-v1-boundaries", "wrong schema")
    require(len(cases) == len({x["id"] for x in cases}) == 20, "incomplete case coverage")
    positive = negative = native = 0
    with tempfile.TemporaryDirectory(prefix="llvm-conditional-canonical-") as tmp:
        root = pathlib.Path(tmp)
        for index, case in enumerate(cases):
            directory = root / str(index)
            directory.mkdir()
            source = directory / "main.atto"
            source.write_bytes(case["source"].encode("utf-8"))
            emitted = run([compiler, "--target=host", source])
            if case["expect"] == "reject":
                require(emitted.returncode > 0 and emitted.stdout == b"" and emitted.stderr.strip(),
                        f"{case['id']}: no clean compiler rejection {emitted}")
                negative += 1
                continue
            require(case["expect"] == "accept", "unknown expected outcome")
            require(emitted.returncode == 0 and emitted.stdout.strip(),
                    f"{case['id']}: compiler failed {emitted.stderr!r}")
            ir = directory / "main.ll"
            ir.write_bytes(emitted.stdout)
            for opt in ("-O0", "-O2"):
                exe = directory / ("guest" + opt)
                linked = run([clang, opt, "-x", "ir", ir, "-o", exe])
                require(linked.returncode == 0 and exe.is_file(),
                        f"{case['id']} {opt}: link failed {linked.stderr!r}")
                executed = run([exe], 10)
                require(executed.returncode == case["expectedReturn"] and not executed.stdout and not executed.stderr,
                        f"{case['id']} {opt}: incorrect native result {executed}")
                native += 1
            positive += 1
    require((positive, negative, native) == (10, 10, 20), "missing corpus execution")
    print(f"LLVM_CONDITIONAL_CANONICAL_PASS accepted={positive} rejected={negative} linked={native} blob={digest}")

if __name__ == "__main__":
    main()
