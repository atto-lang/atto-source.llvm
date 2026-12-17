#!/usr/bin/env python3
"""Exact functional tuple corpus through production LLVM IR and native ELF."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import signal
import subprocess
import tempfile

def require(condition, detail):
    if not condition:
        raise RuntimeError(detail)

def sha(data):
    return hashlib.sha256(data).hexdigest()

def run(*args):
    return subprocess.run(args, capture_output=True, timeout=90,
                          env={"PATH": "/usr/bin:/bin", "LC_ALL": "C"})

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--compiler", type=Path, required=True)
    parser.add_argument("--compiler-sha256", required=True)
    parser.add_argument("--clang", type=Path, required=True)
    parser.add_argument("--opt", choices=["O0", "O2"], required=True)
    a = parser.parse_args()
    compiler = a.compiler.resolve(strict=True)
    clang = a.clang.resolve(strict=True)
    require(sha(compiler.read_bytes()) == a.compiler_sha256, "compiler pin")
    print("SHARED_TUPLE_COMPILER_SHA256", a.compiler_sha256, flush=True)
    data = (Path(__file__).resolve().parent / "fixtures/net-native-tuple-corpus-v1.json").read_bytes()
    blob = hashlib.sha1(b"blob " + str(len(data)).encode() + b"\0" + data).hexdigest()
    require(blob == "d9c3aa4bdb6df10b0a97d384fc5a0d9e7ab09aec", "canonical corpus identity")
    corpus = json.loads(data)
    require(corpus["schema"] == "atto.net.scalar-tuple-guest.v1", "schema")
    kinds = ("positive", "negative", "overflow")
    require([len(corpus[k]) for k in kinds] == [13, 8, 2], "inventory")
    require(len({r["id"] for k in kinds for r in corpus[k]}) == 23, "duplicate id")
    diagnostics = (
        "NATIVE_TUPLE_PATTERN_DUPLICATE_BINDING", "NATIVE_TUPLE_PATTERN_ARITY",
        "NATIVE_TUPLE_PATTERN_SINGLETON", "NATIVE_TUPLE_PATTERN_BODY",
        "NATIVE_TUPLE_PATTERN_TYPE", "NATIVE_TUPLE_PATTERN_BODY",
        "NATIVE_TUPLE_PATTERN_TYPED_DISCARD", "native tuple literal unsupported",
    )
    with tempfile.TemporaryDirectory(prefix="atto-native-shared-tuple-") as tmp:
        for kind in kinds:
            for i, row in enumerate(corpus[kind]):
                source = Path(tmp) / (row["id"] + ".atto")
                ir = source.with_suffix(".ll")
                exe = source.with_suffix(".elf")
                source_bytes = row["source"].encode("utf-8")
                source.write_bytes(source_bytes)
                compiled = run(str(compiler), str(source))
                require(source.read_bytes() == source_bytes, (row["id"], "source mutated"))
                require(sha(compiler.read_bytes()) == a.compiler_sha256, "compiler mutated")
                if kind == "negative":
                    require(compiled.returncode in (1, 2) and not compiled.stdout
                            and diagnostics[i].encode() in compiled.stderr,
                            (row["id"], "wrong native rejection", compiled))
                    require(not ir.exists() and not exe.exists(), "negative artifact")
                    artifact = sha(compiled.stderr)
                else:
                    require(compiled.returncode == 0 and not compiled.stderr
                            and b"define i32 @main(" in compiled.stdout,
                            (row["id"], "real native main IR required", compiled))
                    if kind == "overflow":
                        require(b".with.overflow.i64" in compiled.stdout
                                and b"@llvm.trap" in compiled.stdout, "checked trap IR required")
                    ir.write_bytes(compiled.stdout)
                    linked = run(str(clang), "-" + a.opt, "-x", "ir", str(ir), "-o", str(exe))
                    require(linked.returncode == 0 and exe.is_file(), (row["id"], linked))
                    require(exe.read_bytes()[:4] == b"\x7fELF", "native ELF required")
                    guest = run(str(exe))
                    if kind == "positive":
                        require(0 <= row["expected"] <= 255, "native exit domain")
                        require((guest.returncode, guest.stdout, guest.stderr) ==
                                (row["expected"], b"", b""), (row["id"], guest))
                    else:
                        require(guest.returncode in (-signal.SIGILL, -signal.SIGTRAP)
                                and not guest.stdout and not guest.stderr,
                                (row["id"], "real checked trap required", guest))
                    artifact = sha(exe.read_bytes())
                    print("SHARED_TUPLE_IR", kind, row["id"], sha(ir.read_bytes()), flush=True)
                print("SHARED_TUPLE_PASS", kind, row["id"], sha(source_bytes), artifact, flush=True)
    print("SHARED_TUPLE_CORPUS_PASS", a.opt, "positive=13 negative=8 overflow=2")

if __name__ == "__main__":
    main()
