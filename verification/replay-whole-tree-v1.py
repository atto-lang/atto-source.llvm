"""Replay the unchanged whole-tree theorem, splitting finite coordinates only."""
import re
import subprocess
from pathlib import Path

source = Path(__file__).resolve().parents[1] / "formal/CbcWholeTreeTransferV1.smt2"
s = source.read_text()
# Exact theorem has seven independent push/check/pop queries. Retain all
# declarations, initial-state premises and guard definitions in each replay.
start = s.index("; Universal by arbitrary n,p")
prefix = s[:start]
clauses = re.findall(r"\(push\)\s*([\s\S]*?)\(check-sat\)\s*\(pop\)", s[start:])
assert len(clauses) == 7 and s.count("(check-sat)") == 7
assert "(<= 0 n 5) (<= 0 p 1)" in prefix
assert all("(assert " in c for c in clauses)

def solve(text, expected):
    proc = subprocess.run(["z3", "-in", "-smt2"], input=text, text=True,
                          capture_output=True, timeout=20, check=True)
    assert not proc.stderr, proc.stderr
    assert proc.stdout.strip() == expected, (expected, proc.stdout)

count = 0
# Four obligations depend on n,p; split all twelve coordinate choices.
# Root conservation is coordinate-independent and keeps both dimensions.
for i, clause in enumerate(clauses[:5]):
    points = [(None,None)] if i == 2 else [(n,p) for n in range(6) for p in range(2)]
    for n,p in points:
        pin = "" if n is None else f"(assert (= n {n}))\n(assert (= p {p}))\n"
        solve(prefix + pin + clause + "(check-sat)\n", "unsat")
        count += 1
    print(f"obligation {i+1}: {len(points)} UNSAT", flush=True)
for i, clause in enumerate(clauses[5:], 6):
    solve(prefix + clause + "(check-sat)\n", "sat")
    print(f"obligation {i}: SAT defect witness", flush=True)
assert count == 49
print("CBC_WHOLE_TREE_SPLIT_PASS unsat=49 sat=2")
