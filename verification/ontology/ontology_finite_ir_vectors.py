#!/usr/bin/env python3
"""Deterministic host-only byte fixtures for ATTO-ONTOLOGY-FINITE/1."""
HEADER = b"ATTO-ONTOLOGY-FINITE/1\n"


def emit(status, name, data):
    print(status, name, data.hex(), sep="\t")


base = HEADER + b"C|a|N\nC|b|N\nR|edge|N|N\nR|reach|N|N\nF|edge|a|b\nQ|base|reach,?x,?y|edge,?x,?y\n"
emit("COMPLETE", "empty", HEADER)
emit("COMPLETE", "zero-arity-ground-rule", HEADER + b"R|p\nQ|rule|p\n")
emit("COMPLETE", "512-records", HEADER + b"".join(f"C|a{i:03}|N\n".encode() for i in range(512)))
emit("COMPLETE", "64-byte-id", HEADER + b"C|" + b"a" * 64 + b"|N\n")
emit("COMPLETE", "eight-arguments", HEADER + b"C|a|N\nR|p" + b"|N" * 8 + b"\nF|p" + b"|a" * 8 + b"\n")
emit("COMPLETE", "eight-body-atoms", HEADER + b"R|p\nQ|r|p" + b"|p" * 8 + b"\n")
for name, data in {
    "wrong-version": base.replace(b"FINITE/1", b"FINITE/2"),
    "crlf": base.replace(b"\n", b"\r\n"),
    "duplicate-id": base.replace(b"C|a|N\n", b"C|a|N\nC|a|Other\n"),
    "duplicate-relation": base.replace(b"R|edge|N|N\n", b"R|edge|N|N\nR|edge|N|Other\n"),
    "unbound-head": base.replace(b"reach,?x,?y", b"reach,?x,?z"),
    "variable-fact": base.replace(b"F|edge|a|b", b"F|edge|?x|b"),
    "wrong-arity": base.replace(b"F|edge|a|b", b"F|edge|a"),
    "wrong-type": base.replace(b"C|b|N", b"C|b|Other"),
    "unknown-constant": base.replace(b"F|edge|a|b", b"F|edge|a|z"),
    "unknown-relation": base.replace(b"edge,?x,?y", b"other,?x,?y"),
    "empty-field": base.replace(b"C|a|N", b"C|a|"),
    "unknown-tag": base + b"X|unknown\n",
    "blank-record": base + b"\n",
    "duplicate-rule-id": base + b"Q|base|reach,?x,?y|reach,?x,?y\n",
    "65-byte-id": HEADER + b"C|" + b"a" * 65 + b"|N\n",
    "conflicting-variable-type": HEADER + b"R|p|N|Other\nQ|r|p,?x,?x|p,?x,?x\n",
    "empty-input": b"",
}.items():
    emit("INVALID", name, data)
for name, data in {
    "byte-limit": b"x" * 65537,
    "record-limit": HEADER + b"C|a|N\n" * 513,
    "line-limit": HEADER + b"C|" + b"a" * 1025 + b"|N\n",
    "arity-limit": HEADER + b"R|p" + b"|N" * 9 + b"\n",
    "body-limit": HEADER + b"R|p\nQ|r|p" + b"|p" * 9 + b"\n",
}.items():
    emit("INDETERMINATE", name, data)
for mask in range(512):
    prefix = HEADER + b"C|a|N\nC|b|N\nC|c|N\nR|e|N|N\nR|r|N|N\n"
    facts = b"".join(f"F|e|{'abc'[i//3]}|{'abc'[i%3]}\n".encode() for i in range(9) if mask & (1 << i))
    wire = prefix + facts + b"Q|b|r,?x,?y|e,?x,?y\nQ|t|r,?x,?z|r,?x,?y|e,?y,?z\n"
    emit("COMPLETE", f"graph-{mask}", wire)
    emit("INVALID", f"missing-lf-{mask}", wire[:-1])
    emit("INVALID", f"reorder-{mask}", wire.replace(b"C|a|N\nC|b|N\n", b"C|b|N\nC|a|N\n"))
    emit("INVALID", f"duplicate-{mask}", wire.replace(b"C|a|N\n", b"C|a|N\nC|a|N\n"))
    emit("INVALID", f"non-ascii-{mask}", wire.replace(b"C|a|N", b"C|\xff|N"))
