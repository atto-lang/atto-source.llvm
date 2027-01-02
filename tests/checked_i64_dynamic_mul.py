#!/usr/bin/env python3
"""Dynamic signed multiplication candidates; native execution requires real Atto LLVM."""
import argparse
import hashlib
import json
import pathlib
import platform
import re
import shutil
import signal
import subprocess
import tempfile

MIN, MAX = -(1 << 63), (1 << 63) - 1


def corpus():
    edges = [MIN, MIN + 1, -3037000500, -3037000499, -2, -1, 0, 1, 2,
             3037000499, 3037000500, MAX - 1, MAX]
    for a in edges:
        for b in edges:
            p = a * b
            source = ("fnc multiply(int a, int b): int { return a * b; }\n"
                      f"pub fnc main(): int {{ return multiply({a}, {b}); }}\n")
            yield {"a": str(a), "b": str(b), "source": source,
                   "expected": str(p) if MIN <= p <= MAX else None,
                   "sha256": hashlib.sha256(source.encode()).hexdigest()}


def run(args, *, timeout=30):
    return subprocess.run(args, capture_output=True, timeout=timeout, check=False)


def require_ok(result):
    if result.returncode != 0:
        raise RuntimeError(f"tool failed: {result.args!r}: {result.stderr!r}")


def verify_guest(result, expected, *, wrong_oracle=False):
    if result.stdout or result.stderr:
        raise RuntimeError("unexpected guest output")
    if expected is None:
        if result.returncode != -signal.SIGILL:
            raise RuntimeError(f"expected native llvm.trap, got {result.returncode}")
    elif result.returncode != (43 if wrong_oracle else 42):
        raise RuntimeError(f"full-width guest mismatch: {result.returncode}")


def sha_file(path):
    with open(path, "rb") as file:
        return hashlib.file_digest(file, "sha256").hexdigest()


def source_identity(root, expected_head):
    if not re.fullmatch(r"[0-9a-f]{40}", expected_head):
        raise RuntimeError("expected full Git head SHA")
    def git(*args):
        result = run(["git", "-C", str(root), *args])
        require_ok(result)
        return result.stdout.decode().strip()
    head = git("rev-parse", "HEAD")
    tree = git("rev-parse", "HEAD^{tree}")
    if head != expected_head or git("status", "--porcelain", "--untracked-files=all"):
        raise RuntimeError("source checkout is not the clean expected head")
    return {"source_head": head, "source_tree": tree}


def tool_path(value):
    path = shutil.which(value)
    if path is None:
        raise RuntimeError(f"required executable missing: {value}")
    return str(pathlib.Path(path).resolve(strict=True))


def full_width_module(emitted):
    """Append an oracle-only shim to the exact compiler-produced module."""
    wrappers = re.findall(
        rb"(?m)^define i32 @main\(\) \{\nentry:\n  %answer = call i64 @(atto_func_[0-9]+)\(\)\n"
        rb"  %code = trunc i64 %answer to i32\n  ret i32 %code\n\}", emitted)
    if len(wrappers) != 1:
        raise RuntimeError("unrecognized scalar entry wrapper")
    symbol = wrappers[0]
    definition = rb"(?m)^define internal i64 @" + symbol + rb"\(\) \{"
    if len(re.findall(definition, emitted)) != 1 or b"@__oreslang_guest_main" in emitted:
        raise RuntimeError("unrecognized or colliding full-width entry")
    return emitted + (b"\ndefine i64 @__oreslang_guest_main() {\nentry:\n"
                      b"  %value = call i64 @" + symbol + b"()\n  ret i64 %value\n}\n")


def exported_entry_module(emitted):
    """This compiler exports the full-width entry itself; link its IR unchanged."""
    if len(re.findall(rb"(?m)^define i64 @__oreslang_guest_main\(\) \{", emitted)) != 1:
        raise RuntimeError("missing or repeated full-width entry")
    return emitted


def native(cases, compiler, clang, objcopy, probe, ir_on_stdout):
    observations = []
    with tempfile.TemporaryDirectory(prefix="atto-dynamic-mul-") as tmp:
        work = pathlib.Path(tmp)
        for i, case in enumerate(cases):
            source = work / f"{i}.atto"
            ir = work / f"{i}.ll"
            source.write_bytes(case["source"].encode())
            ir.unlink(missing_ok=True)
            if ir_on_stdout:
                result = run([compiler, "--target=host", str(source)])
            else:
                result = run([compiler, str(source), "-o", str(ir), "--emit-llvm"])
            require_ok(result)
            if result.stderr or (result.stdout and not ir_on_stdout):
                raise RuntimeError("unexpected compiler output")
            if ir_on_stdout:
                ir.write_bytes(result.stdout)
            if not ir.is_file() or ir.is_symlink() or not 16 <= ir.stat().st_size <= 131072:
                raise RuntimeError("missing or invalid IR artifact")
            emitted = ir.read_bytes()
            if case["expected"] is None and (b"llvm.trap" not in emitted or b"with.overflow" not in emitted):
                raise RuntimeError("missing checked-overflow lowering")
            row = {"source_sha256": case["sha256"], "ir_sha256": sha_file(ir),
                   "expected": case["expected"], "modes": {}}
            if case["expected"] is not None:
                adapted = work / "oracle-linked.ll"
                adapted.write_bytes(exported_entry_module(emitted) if ir_on_stdout
                                    else full_width_module(emitted))
                row["oracle_linked_ir_sha256"] = sha_file(adapted)
            for opt in ("-O0", "-O2"):
                obj = work / "guest.o"
                exe = work / "guest"
                obj.unlink(missing_ok=True)
                exe.unlink(missing_ok=True)
                if case["expected"] is None:
                    require_ok(run([clang, opt, "-Wno-override-module", "-x", "ir", str(ir), "-o", str(exe)]))
                    observed = run([str(exe)], timeout=5)
                    verify_guest(observed, None)
                    row["modes"][opt] = {"exit": observed.returncode}
                else:
                    require_ok(run([clang, opt, "-Wno-override-module", "-x", "ir", "-c", str(adapted), "-o", str(obj)]))
                    require_ok(run([objcopy, "--redefine-sym", "main=atto_exit_wrapper", str(obj)]))
                    require_ok(run([clang, opt, "-std=c11", "-Wall", "-Wextra", "-Werror", probe, str(obj), "-o", str(exe)]))
                    observed = run([str(exe), case["expected"]], timeout=5)
                    verify_guest(observed, case["expected"])
                    wrong = str(int(case["expected"]) ^ 1)
                    control = run([str(exe), wrong], timeout=5)
                    verify_guest(control, wrong, wrong_oracle=True)
                    row["modes"][opt] = {"exit": observed.returncode, "wrong_oracle_exit": control.returncode}
            observations.append(row)
    return observations


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler")
    parser.add_argument("--clang")
    parser.add_argument("--objcopy")
    parser.add_argument("--probe")
    parser.add_argument("--source-dir")
    parser.add_argument("--expected-head")
    parser.add_argument("--ir-on-stdout", action="store_true",
                        help="the compiler prints LLVM IR and exports the full-width entry")
    args = parser.parse_args()
    cases = list(corpus())
    if len(cases) != 169 or len({c["sha256"] for c in cases}) != len(cases):
        raise RuntimeError("candidate inventory changed")
    tools = [args.compiler, args.clang, args.objcopy, args.probe]
    values = sum(c["expected"] is not None for c in cases)
    receipt = {"cases": len(cases), "values": values, "overflows": len(cases) - values,
               "execution": "NOT_EXECUTED", "guest_processes": 0, "wrong_oracle_controls": 0}
    if any(tools + [args.source_dir, args.expected_head]):
        if not all(tools + [args.source_dir, args.expected_head]):
            parser.error("native execution requires all tool paths, --source-dir and --expected-head")
        if platform.system() != "Linux" or platform.machine() != "x86_64":
            raise RuntimeError("native SIGILL qualification requires Linux x86_64")
        root = pathlib.Path(args.source_dir).resolve(strict=True)
        identity = source_identity(root, args.expected_head)
        probe = pathlib.Path(args.probe).resolve(strict=True)
        if probe != root / "tests/atto_i64_original_guest_probe.c":
            raise RuntimeError("probe must be the exact source-local oracle")
        paths = [tool_path(x) for x in tools[:3]] + [str(probe)]
        hashes = [sha_file(x) for x in paths]
        observations = native(cases, *paths, args.ir_on_stdout)
        if identity != source_identity(root, args.expected_head) or hashes != [sha_file(x) for x in paths]:
            raise RuntimeError("source or tool changed during execution")
        receipt.update(identity, execution="NATIVE_HARNESS_EXECUTED", guest_processes=2 * len(cases),
                       wrong_oracle_controls=2 * values, results=observations,
                       tool_sha256=dict(zip(("compiler", "clang", "objcopy", "probe"), hashes)))
    print(json.dumps(receipt))


if __name__ == "__main__":
    main()
