"""Prove unchanged whole-tree obligations using a sound finite projection.

For safety queries replace full capacity conjunctions with their local
consequences, a relaxation: the original state space is a subset.
Witness queries retain every original premise and add concrete assignments.
"""
import hashlib
import re
import subprocess
from pathlib import Path

raw = (Path(__file__).resolve().parents[1] / "formal/CbcWholeTreeTransferV1.smt2").read_bytes()
assert hashlib.sha1(b"blob " + str(len(raw)).encode() + b"\0" + raw).hexdigest() == "590378eaaeab93815bb1c868e5b2c1f518876b51"
s = raw.decode()
start = s.index("; Universal by arbitrary n,p")
prefix = s[:start]
clauses = re.findall(r"\(push\)\s*([\s\S]*?)\(check-sat\)\s*\(pop\)", s[start:])
assert len(clauses) == 7 and s.count("(check-sat)") == 7
assert "(<= 0 n 5) (<= 0 p 1)" in prefix
points = [(n,p) for n in range(6) for p in range(2)]
fit = re.search(r"\(define-fun allFit \(\) Bool\s*\(and (?:\(fits \d+ \d+\)\s*){12}\)\)", prefix)
initial = re.search(r"\(assert \(and (?:\(initial \d+ \d+\)\s*){12}\)\)", prefix)
assert fit and initial
for match,name in ((fit,"fits"),(initial,"initial")):
    assert [(int(a),int(b)) for a,b in re.findall(r"\("+name+r" (\d+) (\d+)\)",match.group(0))] == points

def solve(text, expected):
    proc = subprocess.run(["z3", "-in", "-smt2"], input=text, text=True,
                          capture_output=True, timeout=20, check=True)
    assert not proc.stderr, proc.stderr
    assert proc.stdout.strip() == expected, (expected, proc.stdout)

def projection(n,p):
    local = sorted(set([(n,p),(0,0),(0,1)]))
    a = prefix.replace("(declare-const n Int)",f"(define-fun n () Int {n})").replace("(declare-const p Int)",f"(define-fun p () Int {p})")
    a = a.replace(fit.group(0),"(declare-const allFit Bool)",1)
    a = a.replace(initial.group(0),"\n".join(f"(assert (initial {i} {j}))" for i,j in local),1)
    a += "\n" + "\n".join(f"(assert (=> allFit (fits {i} {j})))" for i,j in local) + "\n"
    return a

count = 0
for i,clause in enumerate(clauses[:5]):
    domain = [(0,0)] if i==2 else points
    for n,p in domain:
        solve(projection(n,p)+clause+"(check-sat)\n","unsat")
        count += 1
    print(f"obligation {i+1}: {len(domain)} UNSAT (relaxed premises)",flush=True)

def witness(low_intermediate):
    # Assign every free constant and the entire cap function directly,
    # rather than asking the UF solver to infer a ground interpretation.
    fixed = {"active":"true","peerActive":"false","src":"3","dst":"5",
             "peer":"0","gen":"1","token":"1","q0":"1","q1":"1",
             "r0":"0","r1":"0","n":"0","p":"0"}
    a = prefix
    for name,value in fixed.items():
        kind = "Bool" if name in ("active","peerActive") else "Int"
        old = f"(declare-const {name} {kind})"
        assert a.count(old)==1
        a = a.replace(old,f"(define-fun {name} () {kind} {value})")
    old = "(declare-fun cap (Int Int) Int)"
    assert a.count(old)==1
    expr = "(ite (and (= a 4) (= d 0)) 0 10)" if low_intermediate else "10"
    a = a.replace(old,f"(define-fun cap ((a Int) (d Int)) Int {expr})")
    return a
for i,clause in enumerate(clauses[5:],6):
    solve(witness(i==6)+clause+"(check-sat)\n","sat")
    print(f"obligation {i}: SAT under full original premises",flush=True)
assert count==49
print("CBC_WHOLE_TREE_SPLIT_PASS unsat=49 sat=2")
