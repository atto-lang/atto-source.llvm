"""Real compiler declaration projection and negative admission; no mock compiler."""
import hashlib
import json
import pathlib
import subprocess
import sys
import tempfile

if not __debug__:
    raise RuntimeError('index regression checks require assertions enabled')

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
    assert sum(x["kind"] == "call" and x["fn"] == "main/0"
               and x["callee"] == "add/1" and x["certainty"] == "EXACT" for x in facts) == 1
    assert any(x["kind"] == "flow" and x["fn"] == "add/1"
               and x["src"] == "add/1#x@0" and x["dst"] == "add/1#return"
               and x["rel"] == "DERIVED_FROM" for x in facts)
    assert indexed.stdout == run("--index-facts-v1", source, "src/main.atto").stdout
    assert ordinary.stdout == run(source).stdout
    for key in ["../main.atto", "/main.atto", "src//main.atto", "src/a::b.atto", "a\\b.atto", "x\u0085.atto", "a/./b.atto"]:

        result = run("--index-facts-v1", source, key)
        assert result.returncode == 2 and not result.stdout, key
    for key in ['src/日本語".atto', "src/file name.atto", "main.ores", "src/é/😀.atto"]:
        result=run("--index-facts-v1",source,key)
        assert result.returncode==0, result.stderr
        assert json.loads(result.stdout.splitlines()[0])["unit"]==key
    source.write_text("fnc main(): int { return missing; }\n", encoding="utf-8")
    rejected = run("--index-facts-v1", source, "src/main.atto")
    assert rejected.returncode != 0 and not rejected.stdout


# Independently authored portable scalar declarations. These are reference
# expectations, not outputs from another compiler. Run the same synthetic
# corpus on additional producers before claiming cross-backend parity.
COMMON = json.loads(r'''[{"name":"scalar_order","source":"fnc choose(bool enabled, int first, int second): int {\n  if enabled {\n    return first;\n  }\n  return second;\n}\nfnc main(): int { return choose(true, 21, 42); }\n","expected":[["function","choose/3","choose",3,"top","int",false],["function","main/0","main",0,"top","int",false],["param","choose/3#enabled@0","choose/3","enabled","bool",0,false],["param","choose/3#first@0","choose/3","first","int",1,false],["param","choose/3#second@0","choose/3","second","int",2,false]]},{"name":"scalar_chain","source":"fnc increment(int input): int { return input + 1; }\nfnc twice(int input): int { return input + input; }\nfnc main(): int { return twice(increment(10)); }\n","expected":[["function","increment/1","increment",1,"top","int",false],["function","twice/1","twice",1,"top","int",false],["function","main/0","main",0,"top","int",false],["param","increment/1#input@0","increment/1","input","int",0,false],["param","twice/1#input@0","twice/1","input","int",0,false]]}]''')

COMMON.append({
    "name": "int_order",
    "source": "fnc choose(int first, int second): int { return first - second; }\nfnc main(): int { return choose(42, 21); }\n",
    "expected": [
        ["function","choose/2","choose",2,"top","int",False],
        ["function","main/0","main",0,"top","int",False],
        ["param","choose/2#first@0","choose/2","first","int",0,False],
        ["param","choose/2#second@0","choose/2","second","int",1,False],
    ],
})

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
        digest = hashlib.sha256(source.read_bytes()).hexdigest()
        logical = "src/" + source.name
        result = run("--index-facts-v1", source, logical)
        assert result.returncode == 0, (fixture["name"], result.stderr)
        records = [json.loads(line) for line in result.stdout.splitlines()]
        header = records[0]
        assert header["kind"] == "unit" and header["unit"] == logical
        assert header["schema"] == "atto-index-facts-v1"
        assert header["compiler"] == "atto-source.llvm"
        assert header["source_sha256"] == digest
        assert header["outcome"] == "accepted" and header["precision"] == "none"
        assert all(r["coverage"] == "partial" and r["gaps"] and r["rejected"] is None
                   for r in records[1:] if r["kind"] == "function")
        assert declaration_projection(records[1:]) == sorted(fixture["expected"]), fixture["name"]
        # The old "chain" branch never ran: COMMON names are scalar_order
        # and scalar_chain. Exercise both unsupported body boundaries explicitly.
        if fixture["name"] == "scalar_order":
            owner = "choose/3"
            unsupported = next(r for r in records if r["kind"] == "function" and r["id"] == owner)
            assert "body-not-exported" in unsupported["gaps"]
            assert not any(r.get("fn") == owner and r["kind"] not in ("function", "binding")
                           for r in records), "guarded body leaked partial facts"
            assert any(r["kind"] == "call" and r["fn"] == "main/0"
                       and r["callee"] == "choose/3" for r in records)
        elif fixture["name"] == "scalar_chain":
            owner = "main/0"
            unsupported = next(r for r in records if r["kind"] == "function" and r["id"] == owner)
            assert "body-not-exported" in unsupported["gaps"]
            assert not any(r.get("fn") == owner and r["kind"] not in ("function", "binding")
                           for r in records), "nested call leaked partial facts"
            for fn in ("increment/1", "twice/1"):
                assert any(r["kind"] == "flow" and r["fn"] == fn
                           and r["dst"] == fn + "#return"
                           and r["src"] == fn + "#input@0"
                           and r["rel"] == "DERIVED_FROM" for r in records)
        elif fixture["name"] == "int_order":
            assert digest == "efc616bcd76ee5ea8699ccc0463f75adeac3da7d1a9fe5a960756031a945904f"
            assert sum(r["kind"] == "call" and r["fn"] == "main/0" and r["callee"] == "choose/2"
                       and r["certainty"] == "EXACT" for r in records) == 1
            for param in ("first", "second"):
                assert any(r["kind"] == "flow" and r["fn"] == "choose/2"
                           and r["src"] == "choose/2#" + param + "@0"
                           and r["dst"] == "choose/2#return" and r["rel"] == "DERIVED_FROM"
                           for r in records)
        else:
            raise AssertionError("unhandled common fixture: " + fixture["name"])
        assert result.stdout == run("--index-facts-v1", source, logical).stdout

with tempfile.TemporaryDirectory() as tmp:
    source = pathlib.Path(tmp) / "calls.atto"
    source.write_text(
        "fnc pick(bool b, int x): int { if b { return x; } return 0; }\n"
        "fnc pass(int x): int { return pick(true, x); }\n"
        "fnc computed(int x): int { return pick(true, x + 1); }\n"
        "fnc main(): int { return pass(42); }\n", encoding="utf-8")
    result = run("--index-facts-v1", source, "src/calls.atto")
    assert result.returncode == 0, result.stderr
    records = [json.loads(line) for line in result.stdout.splitlines()]
    calls = [r for r in records if r["kind"] == "call"]
    assert sorted(r["fn"] for r in calls) == ["computed/1", "main/0", "pass/1"]
    edge = next(r for r in calls if r["fn"] == "pass/1")
    assert edge["callee"] == "pick/2" and edge["certainty"] == "EXACT"
    assert edge["args"] == [
        {"reads": [], "direct": False},
        {"reads": ["pass/1#x@0"], "direct": True},
    ]
    computed = next(r for r in calls if r["fn"] == "computed/1")
    assert computed["callee"] == "pick/2" and computed["args"] == [
        {"reads": [], "direct": False},
        {"reads": ["computed/1#x@0"], "direct": False},
    ]
    assert sum(r["kind"] == "flow" and r["fn"] == "computed/1"
               and r["rel"] == "PASSED_DERIVED" and r["src"] == "computed/1#x@0"
               and r["dst"] == "pick/2#param1" for r in records) == 1
    assert all(r["coverage"] == "partial" for r in records if r["kind"] == "function")

with tempfile.TemporaryDirectory() as tmp:
    source = pathlib.Path(tmp) / "locals.atto"
    source.write_text("fnc main(): int { val x = 40; val y = x + 2; return y; }\n", encoding="utf-8")
    result = run("--index-facts-v1", source, "src/locals.atto")
    assert result.returncode == 0, result.stderr
    records = [json.loads(line) for line in result.stdout.splitlines()]
    assert sorted(r["binding"] for r in records if r["kind"] == "ref" and r["access"] == "write") == [
        "main/0#x@0", "main/0#y@0"
    ], records
    assert any(r["kind"] == "flow" and r["src"] == "main/0#y@0"
               and r["dst"] == "main/0#return" and r["rel"] == "COPIED_FROM" for r in records)

with tempfile.TemporaryDirectory() as tmp:
    source = pathlib.Path(tmp) / "scoped.atto"
    source.write_text(
        "fnc main(): int { val x = 40; const y: int = x + 2; return y; }\n",
        encoding="utf-8")
    result = run("--index-facts-v1", source, "src/scoped.atto")
    assert result.returncode == 0, result.stderr
    records = [json.loads(line) for line in result.stdout.splitlines()]
    assert {r["id"]: r["mutable"] for r in records if r["kind"] == "binding"} == {
        "main/0#x@0": False, "main/0#y@0": False
    }, records
    assert any(r["kind"] == "flow" and r["src"] == "main/0#x@0"
               and r["dst"] == "main/0#y@0" and r["rel"] == "DERIVED_FROM"
               for r in records), records

print("LLVM_INDEX_DECLARATIONS_V1_PARTIAL_PASS")


with tempfile.TemporaryDirectory() as tmp:
    source = pathlib.Path(tmp) / "read_order.atto"
    source.write_text("fnc pick(int x): int { return x; }\n"
                      "fnc use(int z, int a): int { return pick(z + a + z); }\n"
                      "fnc main(): int { return use(10, 22); }\n", encoding="utf-8")
    result = run("--index-facts-v1", source, "src/read_order.atto")
    assert result.returncode == 0, result.stderr
    records = [json.loads(line) for line in result.stdout.splitlines()]
    call = next(r for r in records if r["kind"] == "call" and r["fn"] == "use/2")
    assert call["args"] == [{"reads": ["use/2#z@0", "use/2#a@0"], "direct": False}], call

# Actual checked straight-line assignment projection, not SSA equivalence.
with tempfile.TemporaryDirectory() as tmp:
    source=pathlib.Path(tmp)/"mutable.atto"
    cases=[
        ("fnc main(): int { let int x = 10; set x <- x + x; return x; }",
         [("x",True)],[("x","write"),("x","read"),("x","read"),("x","write"),("x","read")],
         [("x","x","DERIVED_FROM"),("return","x","COPIED_FROM")]),
        ("fnc main(): int { let int x = 10; val int y = x; set x <- y; return x; }",
         [("x",True),("y",False)],[("x","write"),("x","read"),("y","write"),("y","read"),("x","write"),("x","read")],
         [("y","x","COPIED_FROM"),("x","y","COPIED_FROM"),("return","x","COPIED_FROM")]),
    ]
    def require(ok,detail):
        if not ok: raise RuntimeError(detail)
    def key(n): return "main/0#return" if n=="return" else "main/0#"+n+"@0"
    for code,bindings,refs,flows in cases:
        source.write_bytes(code.encode())
        result=run("--index-facts-v1",source,"src/mutable.atto")
        require(result.returncode==0,result.stderr)
        records=[json.loads(line) for line in result.stdout.splitlines()]
        require(records[0]["source_sha256"]==hashlib.sha256(code.encode()).hexdigest(),"source digest")
        body=records[2:]
        require([(r["id"],r["name"],r["mutable"]) for r in body if r["kind"]=="binding"]==[(key(n),n,m) for n,m in bindings],body)
        require([(r["binding"],r["access"]) for r in body if r["kind"]=="ref"]==[(key(n),a) for n,a in refs],body)
        require([(r["dst"],r["src"],r["rel"]) for r in body if r["kind"]=="flow"]==[(key(d),key(s),rel) for d,s,rel in flows],body)
        require(len(body)==len(bindings)+len(refs)+len(flows),body)
        require(result.stdout==run("--index-facts-v1",source,"src/mutable.atto").stdout,"nondeterministic facts")
    for code in [
        "fnc main(): int { val int x = 1; set x <- 2; return x; }",
        "fnc main(): int { set x <- 1; return x; }",
        "fnc main(): int { let int x = x; return x; }",
    ]:
        source.write_text(code,encoding="utf-8")
        result=run("--index-facts-v1",source,"src/mutable.atto")
        require(result.returncode!=0 and not result.stdout,code)
print("LLVM_INDEX_MUTABLE_LOCAL_LINEAGE_PASS")
