#!/usr/bin/env python3
"""Execute native Oreslang ternaries and require fail-closed negatives."""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile

CONTRACT_PATH = (
    Path(__file__).resolve().parents[1]
    / "contracts"
    / "v1"
    / "conditional-expression-v1.json"
)
CONTRACT = json.loads(CONTRACT_PATH.read_text(encoding="utf-8"))
assert CONTRACT["schema"] == "oreslang.conditional-expression.v1"
assert CONTRACT["if"]["produces_value"] is False
assert CONTRACT["ternary"]["condition_type"] == "bool"
assert CONTRACT["ternary"]["truthiness_coercion"] is False
assert CONTRACT["ternary"]["associativity"] == "right"
assert CONTRACT["ternary"]["evaluation"]["branches"] == "selected_arm_only"

PORTABLE_POSITIVE = {
    vector["id"]: (vector["source"], vector["result"])
    for vector in CONTRACT["portable_scalar_vectors"]
    if "result" in vector
}
PORTABLE_REJECT = {
    vector["id"]: vector
    for vector in CONTRACT["portable_scalar_vectors"]
    if "reject" in vector
}

PAIR = (
    "define class Pair as\n"
    "  pub let int first = 1;\n"
    "  pub let int second = 2;\n"
    "end\n"
)

POSITIVE = dict(PORTABLE_POSITIVE)
POSITIVE.update({
    "explicit-return-caret-arms": ("pub fnc main(): int { let int answer = true ? { return 40; } : { ^ 7; }; return answer + 2; }", 42),
    "explicit-false-arm": ("pub fnc main(): int { return false ? 7 : { ^ 42; }; }", 42),
    "parenthesized-condition": ("""
pub fnc main(): int {
  return ((20 + 1 == 21)) ? 42 : 7;
}
""", 42),
    "local-initializer": ("""
pub fnc main(): int {
  // This test observes a runtime PHI, not a compile-time const fold.
  val int answer = 7 == 7 ? 40 : 1;
  return answer + 2;
}
""", 42),
    "call-argument": ("""
fnc identity(int value): int {
  return value;
}
pub fnc main(): int {
  return identity(3 == 3 ? 42 : 7);
}
""", 42),
    "effectful-bool-condition": ("""
fnc one(): int {
  return 1;
}
pub fnc main(): int {
  return one() == 1 ? 42 : 7;
}
""", 42),
    "lazy-selected-pure-arm-only": (PAIR + """
fnc select_true(borrow Pair p): int {
  return p.first + 9;
}
fnc select_false(borrow Pair p): int {
  return Integer.div_trunc(99, p.first - p.first);
}
fnc choose(borrow Pair p): int {
  return true
    ? select_true(rt borrow p)
    : select_false(rt borrow p);
}
pub fnc main(): int {
  val Pair p = new Pair();
  return choose(rt borrow p);
}
""", 10),
})


NEGATIVE = {
    "reject-mutating-value-arm": (PAIR + """
fnc select_true(borrow mut Pair p): int {
  p.first = 10;
  return 1;
}
fnc select_false(borrow mut Pair p): int {
  p.first = 99;
  return 2;
}
fnc choose(borrow mut Pair p): int {
  return true
    ? select_true(rt mut borrow p)
    : select_false(rt mut borrow p);
}
pub fnc main(): int {
  let mut Pair p = new Pair();
  choose(rt mut borrow p);
  return p.first;
}
""", "E_IF_EFFECT"),
    "reject-dead-transitive-local-write": ("""
fnc inner(): int {
  let int local = 1;
  set local <- 9;
  return local;
}
fnc outer(): int { return inner(); }
pub fnc main(): int { return true ? 42 : outer(); }
""", "E_IF_EFFECT"),
    "reject-dead-transitive-array-write": ("""
fnc inner(): int {
  let mut Array<int> items = new Array<int>();
  items.add(1);
  items.set(0, 42);
  return items.get(0);
}
pub fnc main(): int { return true ? 42 : inner(); }
""", "E_IF_EFFECT"),
    "reject-dead-mutating-nominal-factory": ("""
define class Shelf as
  pub let mut Array<int> values = new Array<int>();
end
fnc fill(): Shelf {
  val Shelf owner = new Shelf();
  owner.values.add(42);
  return owner;
}
pub fnc main(): int {
  val Shelf owner = true ? new Shelf() : fill();
  return owner.values.size;
}
""", "E_IF_EFFECT"),
    "reject-dead-nominal-constructor-argument-effect": ("""
define class Value as pub val int code; end
fnc noisy(): int { stdio.print("wrong"); return 42; }
pub fnc main(): int {
  val Value owner = true ? new Value(42) : new Value(noisy());
  return owner.code;
}
""", "E_IF_EFFECT"),
    "reject-empty-arm": ("pub fnc main(): int { return true ? {} : 7; }", "E_VALUE_ARM"),
    "reject-bare-record-arm": ("pub fnc main(): int { return true ? {status: 42} : 7; }", "E_VALUE_ARM"),
    "reject-implicit-tail-arm": ("pub fnc main(): int { return false ? 7 : {42}; }", "E_VALUE_ARM"),
    "reject-unsupported-prefix": ("pub fnc main(): int { return true ? { const x: int = 42; return x; } : 7; }", "E_VALUE_ARM"),
    "reject-int-truthiness": (
        PORTABLE_REJECT["reject_integer_truthiness"]["source"],
        "ternary condition requires bool, got int",
    ),
    "reject-missing-colon": ("""
pub fnc main(): int {
  return true ? 42;
}
""", "expected ':'"),
    "reject-optional-param-implicit-wrap": ("""
fnc choose(int? value): int {
  return value;
}
pub fnc main(): int {
  return choose(42);
}
""", "cannot implicitly wrap or erase Option/Result"),
    "reject-optional-presence-still-gated": ("""
fnc choose(int value?): int {
  return value;
}
pub fnc main(): int {
  return choose(42);
}
""", "E_OPTIONAL_FORMAL_ABI_UNSUPPORTED"),
    "reject-divergent-move-state": (PAIR + """
pub fnc main(): int {
  let mut Pair p = new Pair();
  return true ? rt take p.first : p.first;
}
""", "ownership violation: ternary CFG predecessor ownership mismatch"),
    "reject-void-branch": ("""
fnc noop(): void {
  return;
}
pub fnc main(): int {
  return true ? noop() : 7;
}
""", "void call cannot be used as an int expression"),
}


def execute(cmd):
    return subprocess.run(cmd, capture_output=True, text=True, timeout=75)


def compile_and_run(root, name, source, expected, compiler, clang, sanitize):
    src = root / (name + ".ores")
    src.write_text(source)
    # Tree shaking is part of the semantic gate: callees referenced only
    # from ternary arms must remain reachable even though runtime executes one arm.
    produced = execute([compiler, "--tree-shake", str(src)])
    # Exercise tree shaking for the class-valued pure call as well.
    # Effectful arms separately fail before IR emission.
    # Do not silently retry without tree shaking.
    assert produced.returncode == 0 and produced.stdout, (name, produced.stderr)
    assert "ternary.true" in produced.stdout, name
    assert "ternary.false" in produced.stdout, name
    assert "ternary.merge" in produced.stdout, name
    assert "phi i64" in produced.stdout, name

    ll = root / (name + ".ll")
    ll.write_text(produced.stdout)
    executable = root / name
    command = [clang, "-O1", "-x", "ir", str(ll), "-o", str(executable)]
    if sanitize:
        command[1:1] = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
    built = execute(command)
    assert built.returncode == 0, (name, built.stderr)
    ran = execute([str(executable)])
    assert ran.returncode == expected, (name, expected, ran.returncode, ran.stderr)


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--compiler", required=True)
    p.add_argument("--clang", required=True)
    p.add_argument("--sanitize", action="store_true")
    a = p.parse_args()

    with tempfile.TemporaryDirectory(prefix="ores-ternary-") as temp:
        root = Path(temp)
        for name, (source, expected) in POSITIVE.items():
            compile_and_run(root, name, source, expected, a.compiler, a.clang, a.sanitize)

        for name, (source, diagnostic) in NEGATIVE.items():
            src = root / (name + ".ores")
            src.write_text(source)
            rejected = execute([a.compiler, str(src)])
            assert rejected.returncode != 0 and not rejected.stdout, (
                name, rejected.returncode, rejected.stdout)
            assert diagnostic in rejected.stderr, (name, diagnostic, rejected.stderr)

    print(
        "PASS:",
        len(POSITIVE),
        "native ternary executions and",
        len(NEGATIVE),
        "no-IR rejects",
        "ASan/UBSan" if a.sanitize else "",
    )


if __name__ == "__main__":
    main()
