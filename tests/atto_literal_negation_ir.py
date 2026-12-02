#!/usr/bin/env python3
"""Compiler IR regression for pure nonnegative literal negation, not guest execution."""
import hashlib
import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

def require(condition, message):
    if not condition:
        raise RuntimeError(message)

def compile_ir(compiler, directory, name, source):
    path = directory / (name + ".atto")
    path.write_text(source, encoding="utf-8")
    result = subprocess.run(
        [str(compiler), "--tree-shake", "--tree-shake-root=main", "--target=wasm32", str(path)],
        cwd=directory, capture_output=True, text=True, timeout=30)
    require(result.returncode == 0, f"{name}: {result.stderr}")
    ir = result.stdout
    require(re.search(r'^target triple = "wasm32-[^"\n]+"$', ir, re.M) is not None, name + ": target")
    require(path.read_text(encoding="utf-8") == source, name + ": source changed")
    return ir

def function_body(ir, name):
    found = re.findall(r'^define\s+i64\s+@' + re.escape(name) + r'\([^)]*\)[^\n{]*\{\n(.*?)^\}', ir, re.M | re.S)
    require(len(found) == 1, name + ": exact function body required")
    return found[0]

def main():
    compiler = Path(sys.argv[1]).resolve(strict=True)
    before = hashlib.sha256(compiler.read_bytes()).hexdigest()
    helper = "fnc checked(int x, int y): int { return x + y; }\n"
    pairs = [
        ("small", "-2, -1", "-2, i64 -1"),
        ("max-magnitude", "-9223372036854775807, -2", "-9223372036854775807, i64 -2"),
        ("min-literal", "-9223372036854775808, -1", "-9223372036854775808, i64 -1"),
        ("zero", "-0, 2", "0, i64 2"),
    ]
    with tempfile.TemporaryDirectory(prefix="atto-literal-ir-") as temp:
        directory = Path(temp)
        for name, args, expected in pairs:
            source = helper + "pub fnc main(): int { return checked(" + args + "); }\n"
            ir = compile_ir(compiler, directory, name, source)
            entry = function_body(ir, "main")
            require("call i64 @checked(i64 " + expected + ")" in entry, name + ": expected immediate i64 arguments")
            require("with.overflow" not in entry and "llvm.trap" not in entry, name + ": redundant literal control flow")
            require("@llvm.sadd.with.overflow.i64" in function_body(ir, "checked"), name + ": checked addition removed")
            print(json.dumps({"case": name, "source_sha256": hashlib.sha256(source.encode()).hexdigest(),
                              "ir_sha256": hashlib.sha256(ir.encode()).hexdigest(), "result": "literal-immediate"}))
        source = "fnc checked(int x, int y): int { return -x; }\npub fnc main(): int { return checked(-9223372036854775808, 0); }\n"
        ir = compile_ir(compiler, directory, "runtime-min", source)
        body = function_body(ir, "checked")
        require("@llvm.ssub.with.overflow.i64" in body and "llvm.trap" in body and "unreachable" in body, "runtime negation lost checked trap")
        print(json.dumps({"case": "runtime-min", "ir_sha256": hashlib.sha256(ir.encode()).hexdigest(), "result": "checked-runtime-negation"}))
        source = "pub fnc main(): int { return -(-9223372036854775808); }\n"
        ir = compile_ir(compiler, directory, "nested-min", source)
        body = function_body(ir, "main")
        require("@llvm.ssub.with.overflow.i64" in body and "llvm.trap" in body and "unreachable" in body, "minimum negation lost checked trap")
        print(json.dumps({"case": "nested-min", "ir_sha256": hashlib.sha256(ir.encode()).hexdigest(), "result": "checked-minimum-negation"}))
    require(hashlib.sha256(compiler.read_bytes()).hexdigest() == before, "compiler changed during test")
    print("LITERAL_NEGATION_IR_PASS cases=6 IR_ONLY compiler_sha256=" + before)

if __name__ == "__main__":
    main()
