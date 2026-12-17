#!/usr/bin/env python3
"""Host-only finite grounding and exact resource-bound controls."""
from itertools import product

HEADER = b"ATTO-ONTOLOGY-FINITE/1\n"


def emit(status, name, data):
    print(status, name, data.hex(), sep="\t")


accepted = 0
for sig in product(("A", "B"), repeat=3):
    for terms in product(("a", "b", "?x", "?y"), repeat=3):
        h, p, q = terms
        bound = not h.startswith("?") or h in (p, q)
        # The declared domain has one representative per type. Exhaustive
        # grounding therefore gives an independent decision for these rules.
        witness = any(
            all({"a": "A", "b": "B"}[env.get(t, t)] == ty for t, ty in zip(terms, sig))
            for x, y in product(("a", "b"), repeat=2)
            for env in ({"?x": x, "?y": y},)
        )
        good = bound and witness
        accepted += good
        wire = HEADER + (f"C|a|A\nC|b|B\nR|h|{sig[0]}\nR|p|{sig[1]}\nR|q|{sig[2]}\n"
                         f"Q|r|h,{h}|p,{p}|q,{q}\n").encode("ascii")
        emit("COMPLETE" if good else "INVALID", "grounding-" + "-".join(sig + terms), wire)
assert accepted == 100

# 512 canonical C records; shorten the first type by the header size.
records = [f"C|a{i:03}".encode() + b"x" * 60 + b"|" + b"T" * 60 + b"\n" for i in range(512)]
records[0] = records[0][:-1-len(HEADER)] + b"\n"
exact = HEADER + b"".join(records)
assert len(exact) == 65536
emit("COMPLETE", "exact-byte-limit", exact)
extra = exact[:-1] + b"T\n"
assert len(extra) == 65537
emit("INDETERMINATE", "one-byte-over-limit", extra)

constant = b"a" * 60
atom = b"p" + (b"," + constant) * 8
prefix = HEADER + b"C|" + constant + b"|N\nR|p" + b"|N" * 8 + b"\n"
rule = b"Q|" + b"r" * 42 + b"|" + atom + b"|" + atom
assert len(rule) == 1024
emit("COMPLETE", "exact-record-byte-limit", prefix + rule + b"\n")
emit("INDETERMINATE", "one-record-byte-over-limit", prefix + rule.replace(b"Q|r", b"Q|rr", 1) + b"\n")
