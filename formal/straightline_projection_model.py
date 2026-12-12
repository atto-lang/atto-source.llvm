"""Finite model of the closed straight-line fact projection, not the compiler.

Compare a sequential environment implementation with an independent
prefix-inventory oracle. Unsupported bodies must publish no body facts.
"""
from itertools import product

NAMES = ("p", "x", "y")
LOCALS = ("x", "y", "p")
EXPRS = (("const",), ("unsupported",), *(('ref', x) for x in NAMES),
         *(('add', a, b) for a, b in product(NAMES, repeat=2)),
         *(('call', x) for x in NAMES))


def candidate(locals_, result):
    scope = {"p": "p@0"}
    facts = []

    def value(expr, dst):
        kind, *names = expr
        if kind == "unsupported" or any(n not in scope for n in names):
            return False
        refs = [scope[n] for n in names]
        facts.extend(("ref", x) for x in refs)
        if kind == "call":
            facts.append(("call", "id/1", tuple(refs)))
            facts.append(("flow", "id/1#param0", refs[0], "PASSED_AS"))
            facts.append(("flow", dst, "id/1#return", "RETURNED_FROM"))
        elif kind != "const":
            facts.extend(("flow", dst, x, "COPIED_FROM" if kind == "ref" else "DERIVED_FROM")
                         for x in sorted(set(refs)))
        return True

    for name, expr in locals_:
        if name in scope:
            return None
        key = name + "@0"
        facts.append(("binding", key))
        if not value(expr, key):
            return None
        facts.append(("write", key))
        scope[name] = key
    if not value(result, "return"):
        return None
    return tuple(facts)


def oracle(locals_, result):
    names = ("p",) + tuple(n for n, _ in locals_)
    if len(names) != len(set(names)):
        return None
    evaluations = [(name + "@0", expr) for name, expr in locals_] + [("return", result)]
    if any(expr[0] == "unsupported" or not set(expr[1:]) <= set(names[:i+1])
           for i, (_, expr) in enumerate(evaluations)):
        return None
    output = []
    for i, (dst, expr) in enumerate(evaluations):
        if i < len(locals_):
            output.append(("binding", dst))
        uses = tuple(n + "@0" for n in expr[1:])
        output += [("ref", n) for n in uses]
        if expr[0] == "call":
            output += [("call", "id/1", uses),
                       ("flow", "id/1#param0", uses[0], "PASSED_AS"),
                       ("flow", dst, "id/1#return", "RETURNED_FROM")]
        elif expr[0] in ("ref", "add"):
            relation = {"ref": "COPIED_FROM", "add": "DERIVED_FROM"}[expr[0]]
            output += [("flow", dst, n, relation) for n in sorted(set(uses))]
        if i < len(locals_):
            output.append(("write", dst))
    return tuple(output)


def main():
    count = admitted = 0
    declarations = tuple(product(LOCALS, EXPRS))
    for size in range(3):
        for locals_ in product(declarations, repeat=size):
            for result in EXPRS:
                a, b = candidate(locals_, result), oracle(locals_, result)
                if a != b:
                    raise AssertionError((locals_, result, a, b))
                count += 1
                admitted += a is not None
    print(f"STRAIGHTLINE_REFERENCE_MODEL_PASS cases={count} admitted={admitted} rejected={count-admitted}")


if __name__ == "__main__":
    main()
