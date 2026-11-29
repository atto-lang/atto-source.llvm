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
    assert indexed.stdout == run("--index-facts-v1", source, "src/main.atto").stdout
    assert ordinary.stdout == run(source).stdout
    for key in ["../main.atto", "/main.atto", "src//main.atto", "src/a::b.atto", "main.ores"]:
        result = run("--index-facts-v1", source, key)
        assert result.returncode == 2 and not result.stdout, key
    source.write_text("fnc main(): int { return missing; }\n", encoding="utf-8")
    rejected = run("--index-facts-v1", source, "src/main.atto")
    assert rejected.returncode != 0 and not rejected.stdout

print("LLVM_INDEX_DECLARATIONS_V1_PARTIAL_PASS")
