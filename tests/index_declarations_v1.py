"""Real compiler declaration projection and negative admission; no mock compiler."""
import hashlib
import json
import pathlib
import subprocess
import sys
import tempfile

compiler = str(pathlib.Path(sys.argv[1]).resolve())

def run(*args):
    return subprocess.run([compiler, *map(str, args)], capture_output=True, timeout=30)

with tempfile.TemporaryDirectory() as tmp:
    root = pathlib.Path(tmp)
    source = root / "main.atto"
    source.write_text("fnc add(int x): int { return x + 1; }\nfnc main(): int { return add(41); }\n", encoding="utf-8")
    raw = source.read_bytes()
    ordinary = run(source)
    assert ordinary.returncode == 0, ordinary.stderr
    indexed = run("--index-facts-v1", source, "src/main.atto")
    assert indexed.returncode == 0, indexed.stderr
    facts = [json.loads(line) for line in indexed.stdout.splitlines()]
    head = facts[0]
    assert head["schema"] == "atto-index-facts-v1"
    assert head["source_sha256"] == hashlib.sha256(raw).hexdigest()
    assert head["unit"] == "src/main.atto"
    assert head["compiler"] == "atto-source.llvm"
    assert head["outcome"] == "accepted" and head["precision"] == "none"
    functions = {x["id"]: x for x in facts if x["kind"] == "function"}
    assert set(functions) == {"add/1", "main/0"}
    assert all(x["coverage"] == "partial" and x["line"] == 0 and x["gaps"] for x in functions.values())
    params = [x for x in facts if x["kind"] == "binding"]
    assert len(params) == 1 and params[0]["id"] == "add/1#x@0"
    assert params[0]["type"] == "int" and params[0]["param_index"] == 0
    assert any(x["kind"] == "call" and x["fn"] == "main/0"
               and x["callee"] == "add/1" and x["certainty"] == "EXACT" for x in facts)
    assert any(x["kind"] == "flow" and x["fn"] == "add/1"
               and x["src"] == "add/1#x@0" and x["dst"] == "add/1#return"
               and x["rel"] == "DERIVED_FROM" for x in facts)
    assert indexed.stdout == run("--index-facts-v1", source, "src/main.atto").stdout
    assert ordinary.stdout == run(source).stdout
    for key in ["../main.atto", "/main.atto", "src//main.atto", "src/a::b.atto", "main.ores"]:
        result = run("--index-facts-v1", source, key)
        assert result.returncode == 2 and not result.stdout, key
    source.write_text("fnc main(): int { return missing; }\n", encoding="utf-8")
    rejected = run("--index-facts-v1", source, "src/main.atto")
    assert rejected.returncode != 0 and not rejected.stdout


# Byte-for-byte source fixtures and declaration expectations from the Rust/Java
# facts at atto-lang/atto-index.rs commit 2519f2fd3913ac237214dd37f037188a6844f1be.
# This compares a *real LLVM compiler invocation* with the two checked-in
# producer projections. It does not claim fresh Rust or Java compilation.
COMMON = json.loads(r'''[{"name":"bools","source":"fnc pick(bool flag, int a, int b): int {\n  if flag {\n    return a;\n  }\n  return b;\n}\n\nfnc main(): int {\n  val yes = true;\n  val n = pick(yes, 1, 2);\n  val m = pick(!yes, n, 3);\n  return m;\n}\n","sha256":"3f048c216a43244a43a5a2e3881c99ef1ca80458380baf67373526a790f8c1c2","expected":[["function","main/0","main",0,"top","int",false],["function","pick/3","pick",3,"top","int",false],["param","pick/3#a@0","pick/3","a","int",1,false],["param","pick/3#b@0","pick/3","b","int",2,false],["param","pick/3#flag@0","pick/3","flag","bool",0,false]],"source_blob":"21b6b2c8e23e2d999c891e9544f0c2b21de44b9b","rust_facts_blob":"f6d2b4100a6da12f1d1997d25201a1d2a3b3fe5d","java_facts_blob":"7a1c03eda821b03419564e18987fe03c56200d40"},{"name":"chain","source":"fnc normalize(int raw): int {\n  return raw - 3;\n}\n\nfnc parse(int n): int {\n  val doubled = n + n;\n  return doubled;\n}\n\nfnc consume(int payload): int {\n  if payload > 0 {\n    return payload;\n  }\n  return 0;\n}\n\nfnc main(): int {\n  val raw = 9;\n  val normalized = normalize(raw);\n  val request = parse(normalized);\n  val payload = request;\n  return consume(payload);\n}\n","sha256":"ea4046f0583158766a6fa8e170f26498bf57eca7bd9368d4c3dd0ee3c1077119","expected":[["function","consume/1","consume",1,"top","int",false],["function","main/0","main",0,"top","int",false],["function","normalize/1","normalize",1,"top","int",false],["function","parse/1","parse",1,"top","int",false],["param","consume/1#payload@0","consume/1","payload","int",0,false],["param","normalize/1#raw@0","normalize/1","raw","int",0,false],["param","parse/1#n@0","parse/1","n","int",0,false]],"source_blob":"29a48573d94b55d291c55ff0c0d89c097166554c","rust_facts_blob":"a1290f12e2f40e428632997b26a8c1282ff03162","java_facts_blob":"3aedacb34746961d5aad72598710c0fcc382983b"}]''')

def declaration_projection(records):
    rows = []
    for record in records:
        if record["kind"] == "function":
            rows.append(["function", record["id"], record["qname"], record["arity"],
                         record["owner"], record["ret"], record["suspends"]])
        elif record["kind"] == "binding" and record["role"] == "param":
            rows.append(["param", record["id"], record["fn"], record["name"],
                         record["type"], record["param_index"], record["mutable"]])
    return sorted(rows)

with tempfile.TemporaryDirectory() as tmp:
    for fixture in COMMON:
        source = pathlib.Path(tmp) / (fixture["name"] + ".atto")
        source.write_bytes(fixture["source"].encode("utf-8"))
        assert hashlib.sha256(source.read_bytes()).hexdigest() == fixture["sha256"]
        logical = "src/" + source.name
        result = run("--index-facts-v1", source, logical)
        assert result.returncode == 0, (fixture["name"], result.stderr)
        records = [json.loads(line) for line in result.stdout.splitlines()]
        header = records[0]
        assert header["kind"] == "unit" and header["unit"] == logical
        assert header["schema"] == "atto-index-facts-v1"
        assert header["compiler"] == "atto-source.llvm"
        assert header["source_sha256"] == fixture["sha256"]
        assert header["outcome"] == "accepted" and header["precision"] == "none"
        assert all(r["coverage"] == "partial" and r["gaps"] and r["rejected"] is None
                   for r in records[1:] if r["kind"] == "function")
        assert declaration_projection(records[1:]) == sorted(fixture["expected"]), fixture["name"]
        if fixture["name"] == "chain":
            assert any(x["kind"] == "binding" and x["id"] == "main/0#payload@0" for x in records)
            assert any(x["kind"] == "call" and x["callee"] == "normalize/1"
                       and x["fn"] == "main/0" for x in records)
            assert any(x["kind"] == "flow" and x["src"] == "main/0#request@0"
                       and x["dst"] == "main/0#payload@0" and x["rel"] == "COPIED_FROM" for x in records)
            assert not any(x.get("fn") == "consume/1" and x["kind"] not in ("function", "binding")
                           for x in records), "unsupported guarded body emitted facts"
        assert result.stdout == run("--index-facts-v1", source, logical).stdout

print("LLVM_INDEX_DECLARATIONS_V1_PARTIAL_PASS")
