#!/usr/bin/env python3
"""Actual compiler, emitted receipt, and linked native binary; no mocks."""
import hashlib
import json
import pathlib
import subprocess
import sys
import tempfile
sys.dont_write_bytecode = True
from terminal_phi_receipt_oracle import check_terminal_phi_receipt

compiler, clang = map(str, sys.argv[1:])
cases = {
    "scalar_chain": (
        "fnc increment(int input): int { return input + 1; }\n"
        "fnc twice(int input): int { return input + input; }\n"
        "fnc main(): int { return twice(increment(10)); }\n", 22),
    "order": (
        "fnc choose(int first, int second): int { return first - second; }\n"
        "fnc main(): int { return choose(42, 21); }\n", 21),
}
def run(*args, **kw):
    return subprocess.run(args, capture_output=True, timeout=30, **kw)
with tempfile.TemporaryDirectory() as temp:
    root = pathlib.Path(temp)
    for name, (text, want) in cases.items():
        src = root / (name + ".atto")
        src.write_bytes(text.encode("utf-8"))
        unit = "src/" + name + ".atto"
        first = run(compiler, "--index-cfg-v1", str(src), unit)
        assert first.returncode == 0, first.stderr
        receipt = json.loads(first.stdout)
        assert first.stdout == run(compiler, "--index-cfg-v1", str(src), unit).stdout
        assert receipt["producer"] == "atto-source.llvm"
        assert receipt["schema"] == "atto-index-scalar-cfg-v1"
        assert receipt["source_sha256"] == hashlib.sha256(src.read_bytes()).hexdigest()
        assert receipt["unit"] == unit
        main = next(f for f in receipt["functions"] if f["name"] == "main")
        assert main["params"] == [] and main["ret"] == "int"
        assert any(o["op"] == "Call" for b in main["blocks"] for o in b["ops"])
        ir = run(compiler, str(src))
        assert ir.returncode == 0 and ir.stdout, ir.stderr
        ll = root / "guest.ll"
        ll.write_bytes(ir.stdout)
        exe = root / "guest"
        if exe.exists():
            exe.unlink()
        linked = run(clang, str(ll), "-o", str(exe))
        assert linked.returncode == 0 and exe.is_file(), linked.stderr
        guest = run(str(exe))
        assert guest.returncode == want and not guest.stdout and not guest.stderr, guest
        print("CFG_RECEIPT " + json.dumps(receipt, separators=(",", ":")))
        print("GUEST_RESULT fixture=%s value=%d source_sha256=%s guest_sha256=%s" %
              (name, guest.returncode, receipt["source_sha256"], hashlib.sha256(exe.read_bytes()).hexdigest()))
    # Public root main must share the same verified CFG and ordinary native
    # emission path. Exercise dynamic operands so constant folding cannot
    # masquerade as evidence that a checked arithmetic operation was emitted.
    arithmetic_cases = [
        ("add", "a + b", "40, 2", "CheckedAdd", 42),
        ("subtract", "a - b", "44, 2", "CheckedSubtract", 42),
        ("multiply", "a * b", "6, 7", "CheckedMultiply", 42),
        ("intermediate", "(a + b) - b", "9223372036854775807, 1",
         "CheckedAdd", None),
    ]
    for name, expression, args, opcode, expected in arithmetic_cases:
        text = (
            "fnc calculate(int a, int b): int { return " + expression + "; }\n"
            "pub fnc main(): int { return calculate(" + args + "); }\n"
        )
        src = root / (name + ".atto")
        src.write_bytes(text.encode("utf-8"))
        unit = "src/" + name + ".atto"
        cfg = run(compiler, "--index-cfg-v1", str(src), unit)
        assert cfg.returncode == 0 and not cfg.stderr, cfg
        receipt = json.loads(cfg.stdout)
        assert receipt["producer"] == "atto-source.llvm"
        assert receipt["schema"] == "atto-index-scalar-cfg-v1"
        assert receipt["scope"] == "normal-flow-scalar-ssa"
        assert receipt["source_sha256"] == hashlib.sha256(src.read_bytes()).hexdigest()
        assert receipt["unit"] == unit
        assert cfg.stdout == run(compiler, "--index-cfg-v1", str(src), unit).stdout
        fn = next(f for f in receipt["functions"] if f["name"] == "calculate")
        ops = [o for block in fn["blocks"] for o in block["ops"]]
        checked = [o for o in ops if o["op"].startswith("Checked")]
        assert checked[0]["op"] == opcode and checked[0]["left"] == 0 and checked[0]["right"] == 1
        if expected is None:
            assert [o["op"] for o in checked] == ["CheckedAdd", "CheckedSubtract"]
            assert checked[1]["left"] == checked[0]["id"]
        else:
            assert len(checked) == 1
        # Declaration-only admission is unchanged; public CFG is opt-in.
        denied = run(compiler, "--index-facts-v1", str(src), unit)
        assert denied.returncode != 0 and not denied.stdout, denied
        ir = run(compiler, str(src))
        assert ir.returncode == 0 and ir.stdout, ir.stderr
        ll = root / (name + ".ll")
        ll.write_bytes(ir.stdout)
        for opt in ("-O0", "-O2"):
            exe = root / (name + opt)
            linked = run(clang, opt, str(ll), "-o", str(exe))
            assert linked.returncode == 0 and exe.is_file(), linked.stderr
            guest = run(str(exe))
            if expected is None:
                # llvm.trap is terminal; POSIX subprocess reports a signal
                # as a negative return code, not an ordinary guest value.
                assert guest.returncode < 0 and not guest.stdout, guest
            else:
                assert guest.returncode == expected and not guest.stdout and not guest.stderr, guest
            print("CHECKED_CFG_NATIVE fixture=%s opt=%s status=%d source_sha256=%s guest_sha256=%s" %
                  (name, opt, guest.returncode, receipt["source_sha256"],
                   hashlib.sha256(exe.read_bytes()).hexdigest()))
    # Unsupported division projection is distinct from native runtime support.
    # Never accept missing CFG obligations as evidence of division safety.
    for args in ("84, 2", "42, 0"):
        src = root / "division.atto"
        src.write_text("fnc calculate(int a, int b): int { return Integer.div_trunc(a, b); }\n"
                       "pub fnc main(): int { return calculate(" + args + "); }\n",
                       encoding="utf-8")
        rejected = run(compiler, "--index-cfg-v1", str(src), "src/division.atto")
        assert rejected.returncode != 0 and not rejected.stdout, rejected
    print("CHECKED_CFG_NATIVE positives=3 terminal_overflow=1 native_executions=8 division_projection_rejections=2")
    for text, unit in [
        ("fnc main():int{return missing;}", "src/bad.atto"),
        ("fnc main():int{return true;}", "src/bad.atto"),
        ("fnc main():int{return 42;}", "../bad.atto"),
    ]:
        src = root / "bad.atto"
        src.write_text(text, encoding="utf-8")
        result = run(compiler, "--index-cfg-v1", str(src), unit)
        assert result.returncode != 0 and not result.stdout, result
print("LLVM_VERIFIED_CFG_GUEST_PASS positives=2 negatives=3")


# Independent repeated-build check: same source, same IR and link paths,
# interpose BOTH host index modes. No assertion of all-target reproducibility.
with tempfile.TemporaryDirectory() as temp:
    root = pathlib.Path(temp)
    src, ll, exe = root / "stable.atto", root / "stable.ll", root / "stable"
    pairs = 0
    for name, (text, expected) in cases.items():
        src.write_bytes(text.encode("utf-8"))
        raw = src.read_bytes()
        for opt in ("-O0", "-O2"):
            def build():
                ir = run(compiler, str(src))
                assert ir.returncode == 0 and ir.stdout, ir.stderr
                ll.write_bytes(ir.stdout)
                linked = run(clang, opt, str(ll), "-o", str(exe))
                assert linked.returncode == 0, linked.stderr
                return ir.stdout, exe.read_bytes()
            before = build()
            for unit in ("logical", "src/日本😀/a\"b", "src/e\u0301"):
                facts = run(compiler, "--index-facts-v1", str(src), unit)
                cfg = run(compiler, "--index-cfg-v1", str(src), unit)
                assert facts.returncode == cfg.returncode == 0, (facts.stderr, cfg.stderr)
                a = json.loads(facts.stdout.splitlines()[0])
                b = json.loads(cfg.stdout)
                assert a["unit"] == b["unit"] == unit
                assert a["source_sha256"] == b["source_sha256"] == hashlib.sha256(raw).hexdigest()
                assert src.read_bytes() == raw
            assert before == build(), (name, opt, "indexing changed IR/native bytes")
            guest = run(str(exe))
            assert guest.returncode == expected and not guest.stdout and not guest.stderr
            pairs += 1
    assert pairs == 4
    print("LLVM_INDEX_NATIVE_INVARIANCE pairs=4 guest_calls=4 identity_pairs=12")

# The independent receipt oracle must reject its own mutation controls.
for mode in ([], ['-O']):
    controls = run(sys.executable, '-B', *mode, str(pathlib.Path(__file__).with_name('terminal_phi_receipt_oracle.py')))
    if controls.returncode != 0 or b'TERMINAL_PHI_ORACLE_CONTROLS positive=2 mutations=20' not in controls.stdout:
        raise AssertionError(controls.stderr or controls.stdout)
# Terminal value-if: checked Boolean ABI normalization, per-predecessor
# selection of the verified LLVM PHI operand, native guest correspondence.
with tempfile.TemporaryDirectory() as temp:
    root=pathlib.Path(temp)
    src,ll,exe=root/"branch.atto",root/"branch.ll",root/"branch"
    for flag,want in (("true",42),("false",7)):
        text=("fnc pick(bool enabled,int a,int b): int { return if enabled then a else b fi; }\n"
              "fnc main(): int { return pick("+flag+",42,7); }\n")
        src.write_bytes(text.encode())
        ir=run(compiler,str(src))
        assert ir.returncode==0 and ir.stdout,ir.stderr
        cfg=run(compiler,"--index-cfg-v1",str(src),"src/branch.atto")
        assert cfg.returncode==0 and cfg.stdout,(cfg.stderr,ir.stdout)
        doc=json.loads(cfg.stdout)
        check_terminal_phi_receipt(doc, flag == 'true')
        fs={f["name"]:f for f in doc["functions"]}
        pick=fs["pick"]
        assert pick["params"]==["bool","int","int"],pick
        entry=next(b for b in pick["blocks"] if b["id"]==pick["entry"])
        assert entry["ops"][0]=={"id":0,"type":"bool","op":"Argument","integer":"0"},entry
        assert entry["term"]["op"]=="branch",entry
        assert cfg.stdout==run(compiler,"--index-cfg-v1",str(src),"src/branch.atto").stdout
        assert ir.stdout==run(compiler,str(src)).stdout
        ll.write_bytes(ir.stdout)
        for opt in ("-O0","-O2"):
            linked=run(clang,opt,str(ll),"-o",str(exe))
            assert linked.returncode==0,linked.stderr
            guest=run(str(exe))
            assert guest.returncode==want and not guest.stdout and not guest.stderr,guest
    for text in (
        "fnc main():int{return if 1 then 42 else 7 fi;}",
        "fnc main():int{return if true then 42 else false fi;}",
        "fnc main():int{return if true then 42 else missing fi;}",
    ):
        src.write_text(text,encoding="utf-8")
        denied=run(compiler,"--index-cfg-v1",str(src),"src/invalid.atto")
        assert denied.returncode!=0 and not denied.stdout,denied
    print("LLVM_TYPED_TERMINAL_PHI_PASS fixtures=2 native_calls=4 negatives=3")
