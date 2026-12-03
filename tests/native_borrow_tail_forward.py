#!/usr/bin/env python3
"""Real compiler forwarding gate; IR identity is not physical-register evidence."""
import argparse
import pathlib
import re
import subprocess
import tempfile

def run(args, timeout=60):
    return subprocess.run(args, capture_output=True, text=True, timeout=timeout)

def need(condition, message):
    if not condition:
        raise RuntimeError(message)

def body(ir, name):
    match = re.search(r"^define\\b[^\\n]*@" + re.escape(name) +
                      r"\\(([^\\n]*)\\)[^\\n]*\\{\\n(.*?)^}", ir, re.M | re.S)
    need(match is not None, "missing source function " + name)
    return match.group(1), match.group(2)

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--compiler", required=True)
    parser.add_argument("--clang", required=True)
    args = parser.parse_args()
    fixture = pathlib.Path(__file__).parent / "fixtures/ownership-bang-v1/borrow-tail-forward.atto"
    result = run([args.compiler, str(fixture)])
    need(result.returncode == 0 and not result.stderr, result.stderr)
    params, forward = body(result.stdout, "forward")
    _, owner = body(result.stdout, "local_owner")
    need(re.search(r"\\bptr\\s+%value\\b", params), "missing pointer argument")
    need(re.search(r"\\btail call i64 @inspect\\(ptr %value\\)", forward),
         "forward must reuse the incoming SSA pointer and carry a tail hint")
    need(not re.search(r"\\b(alloca|store)\\b", forward), "forward materialized a stack copy")
    need(not re.search(r"\\b(?:musttail|tail) call i64 @forward", owner),
         "local-owner stack borrow incorrectly marked tail")
    with tempfile.TemporaryDirectory() as temp:
        ir = pathlib.Path(temp) / "guest.ll"
        ir.write_text(result.stdout)
        for opt in ("0", "2"):
            binary = pathlib.Path(temp) / ("guest-" + opt)
            linked = run([args.clang, "-O" + opt, "-x", "ir", str(ir), "-o", str(binary)])
            need(linked.returncode == 0, linked.stderr)
            executed = run([str(binary)], timeout=10)
            need(executed.returncode == 42 and not executed.stderr, "wrong guest behavior at O" + opt)
    print("PASS real borrow tail-forward IR and O0/O2 execution; physical register allocation unclaimed")

if __name__ == "__main__":
    main()
