#!/usr/bin/env python3
"""Historical native LLVM scalar compiler regressions (non-normative).

Stage 1 intentionally admits only generics whose concrete representation is
int64. This test never treats unsupported classes/actors as generic support.
"""
import argparse
import json
import re
from pathlib import Path
import subprocess
import tempfile

VALID = {
    # Both runtime label spellings are semantic aliases; type arguments keep '='.
    "dual-label-colon": ("""fnc combine<T=int>(T a, T b): int { return a * 10 + b; }
pub fnc main(): int { return combine<T=int>(b: 2, a: 4); }
""", 42),
    "dual-label-equals": ("""fnc combine<T=int>(T a, T b): int { return a * 10 + b; }
pub fnc main(): int { return combine<T=int>(b = 2, a = 4); }
""", 42),
    "dual-label-mixed": ("""fnc combine<T=int>(T a, T b): int { return a * 10 + b; }
pub fnc main(): int { return combine<T=int>(b: 2, a = 4); }
""", 42),
    "dual-label-reverse-mixed": ("""fnc combine<T=int>(T a, T b): int { return a * 10 + b; }
pub fnc main(): int { return combine<T=int>(b = 2, a: 4); }
""", 42),
    "dual-label-comment": ("""fnc combine<T=int>(T a, T b): int { return a * 10 + b; }
pub fnc main(): int { return combine<T=int>(b /* gap */ = 2, a: 4); }
""", 42),
    "dual-label-positional-prefix": ("""fnc combine<T=int>(T a, T b): int { return a * 10 + b; }
pub fnc main(): int { return combine<T=int>(4, b = 2); }
""", 42),
    "dual-label-lexical-ir": ("""fnc source_two(): int { return 2; }
fnc source_four(): int { return 4; }
fnc combine<T=int>(T a, T b): int { return a * 10 + b; }
pub fnc main(): int { return combine<T=int>(b = source_two(), a: source_four()); }
""", 42),
    "explicit-scalar": ("""fnc identity<T>(T value): T { return value; }
pub fnc main(): int { return identity<int>(42); }
""", 42),
    "inferred-scalar": ("""fnc identity<T>(T value): T { return value; }
pub fnc main(): int { return identity(42); }
""", 42),
    "dependent-default": ("""fnc add<A, B=int, C=B>(A x, B y): int { return x + y; }
pub fnc main(): int { return add<int>(19, 23); }
""", 42),
    "named-override": ("""fnc add<A, B=int, C=B>(A x, B y): int { return x + y; }
pub fnc main(): int { return add<C=int, A=int>(19, 23); }
""", 42),
    "inferred-explicit-hole": ("""fnc identity<T=int>(T value): T { return value; }
pub fnc main(): int { return identity<T=_>(42); }
""", 42),
    "default-omission": ("""fnc fixed<T=int>(): int { return 42; }
pub fnc main(): int { return fixed(); }
""", 42),
    "specialization-reuse": ("""fnc identity<T>(T value): T { return value; }
pub fnc main(): int { return identity<int>(20) + identity(22); }
""", 42),
    "nested-generic-direct-chain": ("""fnc leaf<T>(T value): T { return value; }
fnc outer<T>(T value): T { return leaf(value); }
pub fnc main(): int { return outer<int>(42); }
""", 42),
    "dependent-chain": ("""fnc sum<A, B=A, C=B, D=C>(A x, B y): int { return x + y; }
pub fnc main(): int { return sum<A=int, D=int>(19, 23); }
""", 42),
    "positional-plus-named": ("""fnc add<A, B=int, C=B>(A x, B y): int { return x + y; }
pub fnc main(): int { return add<int, C=int>(19, 23); }
""", 42),
    "inferred-hole-with-other-default": ("""fnc identity<A, B=int>(A value): A { return value; }
pub fnc main(): int { return identity<_, B=int>(42); }
""", 42),
}
INVALID = {
    "dual-label-duplicate": ("""fnc combine<T=int>(T a, T b): int { return a * 10 + b; }
pub fnc main(): int { return combine<T=int>(a: 4, a = 2); }
""", "duplicate named argument"),
    "dual-label-reverse-duplicate": ("""fnc combine<T=int>(T a, T b): int { return a * 10 + b; }
pub fnc main(): int { return combine<T=int>(a = 4, a: 2); }
""", "duplicate named argument"),
    "dual-label-positional-after": ("""fnc combine<T=int>(T a, T b): int { return a * 10 + b; }
pub fnc main(): int { return combine<T=int>(a = 4, 2); }
""", "positional argument cannot follow named argument"),
    "missing-required": ("""fnc fixed<T>(): int { return 42; }
pub fnc main(): int { return fixed(); }
""", "cannot infer generic parameter"),
    "uninferable-hole": ("""fnc fixed<T=int>(): int { return 42; }
pub fnc main(): int { return fixed<_>(); }
""", "cannot infer generic parameter"),
    "nested-nonscalar": ("""fnc fixed<T=int>(): int { return 42; }
pub fnc main(): int { return fixed<Array<int>>(); }
""", "native scalar generic type requires int"),
    "unknown-type": ("""fnc fixed<T=int>(): int { return 42; }
pub fnc main(): int { return fixed<bool>(); }
""", "native scalar generic type requires int"),
    "duplicate-named": ("""fnc fixed<T=int>(): int { return 42; }
pub fnc main(): int { return fixed<T=int, T=int>(); }
""", "too many generic type arguments"),
    "unknown-named": ("""fnc fixed<T=int>(): int { return 42; }
pub fnc main(): int { return fixed<Other=int>(); }
""", "unknown named generic argument"),
    "positional-after-named": ("""fnc add<A, B=int>(A x, B y): int { return x + y; }
pub fnc main(): int { return add<B=int, int>(19, 23); }
""", "positional generic argument after named argument"),
    "forward-default": ("""fnc invalid<A=B, B=int>(): int { return 42; }
pub fnc main(): int { return invalid<int>(); }
""", "forward or self-referential generic default"),
    "generic-main": ("""pub fnc main<T=int>(): int { return 42; }
""", "native entrypoint main cannot be generic"),
    "bad-nested-hole": ("""fnc fixed<T=int>(): int { return 42; }
pub fnc main(): int { return fixed<Option<_>>(); }
""", "native scalar generic type requires int"),
    "dependent-hole-cannot-default": ("""fnc fixed<A=int, B=A>(): int { return 42; }
pub fnc main(): int { return fixed<A=_>(); }
""", "cannot infer generic parameter"),
    "unknown-named-override": ("""fnc fixed<A, B=int>(): int { return 42; }
pub fnc main(): int { return fixed<C=int>(); }
""", "unknown named generic argument"),
    "duplicate-generic-declaration": ("""fnc fixed<A, A=int>(): int { return 42; }
pub fnc main(): int { return fixed<int>(); }
""", "duplicate generic parameter"),
    "self-dependent-default": ("""fnc fixed<A=A>(): int { return 42; }
pub fnc main(): int { return fixed(); }
""", "forward or self-referential generic default"),
}

_CASE_ID = re.compile(r"generics\.scalar\.[a-z0-9]+(?:-[a-z0-9]+)*\Z")
_MAX_CAPTURE = 2 * 1024 * 1024


def _unique_json_object(pairs):
    obj = {}
    for key, value in pairs:
        if key in obj:
            raise AssertionError(f"duplicate generic contract JSON key: {key}")
        obj[key] = value
    return obj


def _reject_json_constant(token):
    raise AssertionError(f"nonfinite JSON value in generic contract: {token}")


def load_shared_conformance(contract):
    """Validate an explicit synthetic LLVM regression contract only."""
    contract = Path(contract)
    if contract.stat().st_size > 1_048_576:
        raise AssertionError("generic conformance contract exceeds 1 MiB")
    payload = json.loads(
        contract.read_text(encoding="utf-8"),
        object_pairs_hook=_unique_json_object,
        parse_constant=_reject_json_constant,
    )
    if not isinstance(payload, dict):
        raise AssertionError("generic conformance contract must be an object")
    if set(payload) not in ({"schema_version", "scope", "cases"},
                            {"schema_version", "scope", "cases", "notes"}):
        raise AssertionError("unexpected generic contract top-level fields")
    if "notes" in payload and (not isinstance(payload["notes"], str)
                               or len(payload["notes"]) > 4096):
        raise AssertionError("invalid or oversized generic contract notes")
    if not isinstance(payload, dict) or payload.get("schema_version") != "1.0.0":
        raise AssertionError("unsupported generic conformance contract schema")
    if payload.get("scope") != "native-scalar-i64-only":
        raise AssertionError("unsupported generic conformance scope")
    cases = payload.get("cases")
    if not isinstance(cases, list) or not 1 <= len(cases) <= 256:
        raise AssertionError("generic conformance cases must be a nonempty bounded list")
    seen = set(VALID) | set(INVALID)
    valid, invalid = {}, {}
    for case in cases:
        if not isinstance(case, dict):
            raise AssertionError("generic conformance case must be an object")
        identifier = case.get("id")
        if not isinstance(identifier, str) or not _CASE_ID.fullmatch(identifier):
            raise AssertionError(f"invalid generic conformance ID: {identifier!r}")
        if identifier in seen:
            raise AssertionError(f"duplicate or colliding generic conformance ID: {identifier}")
        seen.add(identifier)
        source = case.get("source")
        if not isinstance(source, str) or not source.strip() or len(source) > 65_536 or "\x00" in source:
            raise AssertionError(f"{identifier}: invalid or oversized generic source")
        kind = case.get("kind")
        if kind == "native_exit":
            if set(case) != {"id", "kind", "source", "expected_exit"}:
                raise AssertionError(f"{identifier}: invalid native_exit fields")
            status = case["expected_exit"]
            if type(status) is not int or not 0 <= status <= 255:
                raise AssertionError(f"{identifier}: exit code must be an integer in 0..255")
            valid[identifier] = (source, status)
        elif kind == "diagnostic":
            if set(case) != {"id", "kind", "source", "expected_substring"}:
                raise AssertionError(f"{identifier}: invalid diagnostic fields")
            diagnostic = case["expected_substring"]
            if not isinstance(diagnostic, str) or not diagnostic.strip() or len(diagnostic) > 256 or "\x00" in diagnostic:
                raise AssertionError(f"{identifier}: diagnostic must be a nonempty bounded string")
            invalid[identifier] = (source, diagnostic)
        else:
            raise AssertionError(f"unsupported generic conformance case {identifier}")
    return valid, invalid


def run(argv):
    # Disk-backed capture bounds Python memory even for misbehaving tools.
    with tempfile.TemporaryFile() as out, tempfile.TemporaryFile() as err:
        result = subprocess.run(argv, stdout=out, stderr=err,
                                timeout=65, check=False)
        out.seek(0, 2)
        err.seek(0, 2)
        if out.tell() > _MAX_CAPTURE or err.tell() > _MAX_CAPTURE:
            raise AssertionError("generic tool emitted oversized stdout/stderr")
        out.seek(0)
        err.seek(0)
        return subprocess.CompletedProcess(argv, result.returncode,
                                           out.read(), err.read())

def verify(compiler, clang):
    with tempfile.TemporaryDirectory(prefix="oreslang-native-generics-") as tmp:
        tmp = Path(tmp)
        for name, (source, exit_code) in VALID.items():
            path = tmp / (name + ".atto")
            path.write_text(source)
            result = run([str(compiler), str(path)])
            if result.returncode or not result.stdout.startswith(b"; ModuleID"):
                raise AssertionError(f"{name}: compiler rc={result.returncode}, stderr={result.stderr!r}")
            # A source-level generic is only an AOT specialization when
            # LLVM contains a compiler-generated concrete symbol, not an
            # erased unspecialized generic entry or a runtime lookup.
            if name == "specialization-reuse":
                ir = result.stdout.decode("utf-8")
                symbol = r'@(?:"identity\$atto_g1\$int"|identity\$atto_g1\$int)'
                definitions = re.findall(
                    rf'(?m)^define\s+internal\s+[^\n]*?{symbol}\s*\(', ir)
                direct_calls = re.findall(
                    rf'\bcall\s+[^\n]*?{symbol}\s*\(', ir)
                if len(definitions) != 1 or len(direct_calls) != 2:
                    raise AssertionError(
                        f"generic AOT must emit one reused exact symbol; "
                        f"defs={len(definitions)}, calls={len(direct_calls)}")
                if re.search(r'(?m)^define\s+[^\n]*?@identity\s*\(', ir):
                    raise AssertionError("uninstantiated generic symbol still emitted")
            if name == "nested-generic-direct-chain":
                ir = result.stdout.decode("utf-8")
                for callee in ("leaf", "outer"):
                    symbol = rf'@(?:"{callee}\$atto_g1\$int"|{callee}\$atto_g1\$int)'
                    defs = re.findall(rf'(?m)^define\s+internal\s+[^\n]*?{symbol}\s*\(', ir)
                    calls = re.findall(rf'\bcall\s+[^\n]*?{symbol}\s*\(', ir)
                    if len(defs) != 1 or len(calls) != 1:
                        raise AssertionError(
                            f"{name}: missing exact frozen static call witness for {callee}: "
                            f"definitions={len(defs)}, calls={len(calls)}")
                if re.search(r'(?m)^define\s+[^\n]*?@(leaf|outer)\s*\(', ir):
                    raise AssertionError("nested generic emitted an unspecialized fallback")
            if name == "dual-label-lexical-ir":
                # Require exactly one direct call to each operand, in lexical
                # order rather than formal/ABI order.
                two = b"call i64 @source_two()"
                four = b"call i64 @source_four()"
                if (result.stdout.count(two) != 1 or result.stdout.count(four) != 1
                        or result.stdout.index(two) >= result.stdout.index(four)):
                    raise AssertionError("named arguments reordered or duplicated in LLVM IR")
            ll = tmp / (name + ".ll")
            exe = tmp / name
            ll.write_bytes(result.stdout)
            linking = run([str(clang), "-Wno-override-module", "-x", "ir", str(ll), "-o", str(exe)])
            if linking.returncode:
                raise AssertionError(f"{name}: Clang failed: {linking.stderr!r}")
            executed = run([str(exe)])
            if executed.returncode != exit_code:
                raise AssertionError(f"{name}: guest exit {executed.returncode}, expected {exit_code}, stderr={executed.stderr!r}")
            print(f"PASS guest {name}: {exit_code}", flush=True)
        for name, (source, diagnostic) in INVALID.items():
            path = tmp / (name + ".atto")
            path.write_text(source)
            result = run([str(compiler), str(path)])
            if result.returncode == 0 or result.returncode < 0 or result.stdout:
                raise AssertionError(f"{name}: compiler must reject before IR, rc={result.returncode}")
            if diagnostic.encode() not in result.stderr:
                raise AssertionError(f"{name}: expected {diagnostic!r}, got {result.stderr!r}")
            print(f"PASS reject {name}: {diagnostic}", flush=True)

if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--compiler", type=Path, required=True)
    parser.add_argument("--clang", type=Path, required=True)
    args = parser.parse_args()
    verify(args.compiler.resolve(), args.clang.resolve())
