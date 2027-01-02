#!/usr/bin/env python3
"""Real Oreslang source -> LLVM -> Clang -> native actor scheduler regression."""
import argparse
import pathlib
import re
import hashlib
import subprocess
import tempfile
import sys

# All compiler, IR and guest-execution assertions below are conformance gates.
# Python -O / PYTHONOPTIMIZE strips assertions and would falsely report PASS.
if not __debug__:
    raise SystemExit("source actor parity validation refuses optimized Python: assertions are required")

def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, timeout=90, **kw)

def expected_prefix_last(name, actor_index, processed):
    if processed == 0:
        return 0
    if name == "actor-logical-frame-aot-two-actors.atto":
        return [1, 42][actor_index] if processed else 0
    if name == "source-actor-fifo-ten.ores":
        value = 0
        for n in range(1, processed + 1):
            value = value * 11 + n
        return value
    if name == "source-actor-scoped-owned-i64.ores":
        value = 0
        for n in range(1, processed + 1):
            value = 2 * (value + n)
        return value
    if name in {"source-actor-two-owned-heaps.ores",
                "source-actor-two-owned-heaps.atto"}:
        value = 0
        start = 1 if actor_index == 0 else 5
        for n in range(start, start + processed):
            value = 2 * (value + n)
        return value
    if name == "source-actor-heap-turnover.ores":
        return sum(([7, 3], [100, 2], [5])[actor_index][:processed])
    if name == "source-actor-interleaved-stop.ores":
        sequences = ([1], [3, 4])
        return sum(sequences[actor_index][:processed])
    if name == "source-actor-counter-four-mailbox.ores":
        sequences = ([1, 2, 3, 4], [7, 8])
        return sum(sequences[actor_index][:processed])
    if name == "source-actor-checked-id-v1/stateless.atto":
        # No state: the last result is the last processed message plus one.
        return [1, 2][processed - 1] + 1
    return sum([1, 2][:processed])

def parse_native_decimal(value, *, signed=False):
    """Parse only bounded, canonical ASCII C uint64_t/int64_t output."""
    assert isinstance(value, str) and value, ("empty native integer", value)
    negative = signed and value.startswith("-")
    digits = value[1:] if negative else value
    assert digits and len(digits) <= 20 and digits.isascii() and digits.isdecimal(), (
        "invalid or oversized native integer", value)
    assert (len(digits) == 1 or not digits.startswith("0")) and (
        not negative or digits != "0"), ("noncanonical native integer", value)
    number = int(value)
    if signed:
        assert -(1 << 63) <= number <= (1 << 63) - 1, (
            "native signed integer overflow", value)
    else:
        assert 0 <= number <= (1 << 64) - 1, (
            "native unsigned integer overflow", value)
    return number


def parse_actor_receipt(line):
    """Strictly parse native actor completion, matching the C fprintf ABI."""
    assert line.isascii(), ("non-ASCII actor receipt", line)
    parts = line.split()
    marker = "SOURCE_ACTOR_SPAWN_STOP_VERIFIED"
    assert parts and parts[0] == marker and line == " ".join(parts), (
        "noncanonical actor receipt framing", line)
    order = (
        "constructor_on_worker", "released", "ready", "accepted",
        "processed", "abandoned", "last", "successful", "failed", "failure_code",
    )
    fields = {}
    for field in parts[1:]:
        key, sep, value = field.partition("=")
        assert sep and key in order and key not in fields, (
            "unknown or repeated actor receipt field", field)
        fields[key] = parse_native_decimal(value, signed=key == "last")
    assert tuple(fields) == order, ("missing or reordered actor receipt fields", fields)
    assert fields["released"] == 1, ("native actor release not verified", fields)
    assert fields["constructor_on_worker"] in (0, 1), fields
    assert fields["ready"] in (0, 1), ("invalid readiness receipt", fields)
    assert fields["successful"] + fields["failed"] == fields["processed"], fields
    assert (fields["failed"] == 0) == (fields["failure_code"] == 0), fields
    # Immediate stop may win before initialization. Preserve cancellation.
    if fields["constructor_on_worker"] == 0:
        assert fields["ready"] == fields["processed"] == fields["last"] == 0, fields
    return fields


def parse_native_control_receipt(line, marker, expected, dynamic=()):
    """Parse one complete C runtime control trace, rejecting prefix forgeries."""
    assert line.isascii(), ("non-ASCII native control trace", line)
    parts = line.split()
    assert parts and parts[0] == marker and line == " ".join(parts), (
        "noncanonical native control trace", line)
    order = (*expected, *dynamic)
    assert len(set(order)) == len(order), ("duplicate expected control field", order)
    fields = {}
    for field in parts[1:]:
        key, sep, value = field.partition("=")
        assert sep and key in order and key not in fields, (
            "extra or duplicate native control field", field)
        fields[key] = parse_native_decimal(value)
    assert tuple(fields) == order, ("missing/reordered native control fields", fields)
    for key, required in expected.items():
        assert fields[key] == required, (
            "native control field value mismatch", marker, key, fields)
    return fields


PANIC_CALL = "  call void @oreslang_source_actor_panic()"


def split_panic_exits(ir, name):
    """Blank out panic-exit blocks (keeping line numbers) and return them as
    (label line index, instruction lines)."""
    lines = ir.splitlines()
    label = re.compile(r"^[A-Za-z0-9_.$-]+:(?:\s*;.*)?$")
    exits = []
    for index, line in enumerate(lines):
        if line != PANIC_CALL:
            continue
        start = next((i for i in range(index, -1, -1) if label.match(lines[i])), None)
        end = next((i for i in range(index, len(lines))
                    if not lines[i].strip() or lines[i] == "}" or label.match(lines[i])), None)
        assert start is not None and end is not None, (name, "malformed panic exit", index)
        exits.append((start, lines[start + 1:end]))
        lines[start:end] = [""] * (end - start)
    return "\n".join(lines), exits


def verify_native_owned_ir(ir, name):
    """Prove two issued three-word native tokens and subsequent LIFO drops.

    A message constant "i64 3" is not ownership evidence. Every ownership
    event must appear in one defined LLVM function, in causal instruction
    order; mismatched tokens or extra/dropped operations fail closed.

    A panic exit (a block calling oreslang_source_actor_panic) leaves the
    handler early. It must drop exactly the tokens issued so far, in LIFO
    order, before reporting the panic. The normal path is checked without them.
    """
    original_lines = ir.splitlines()
    ir, panic_exits = split_panic_exits(ir, name)
    alloca = re.compile(
        r"^\s*%([A-Za-z_.$][A-Za-z0-9_.$-]*\.actor\.owned\.token)"
        r"\s*=\s*alloca\s+\[3 x i64\](?:,\s*align\s+\d+)?\s*$"
    )
    call = re.compile(
        r"^\s*(?:%[\w.$-]+ = call i32 @|call void @)(ores_actor_i64_heap_scoped_(?:try_new|drop))"
        r"\((.*)\)\s*$"
    )
    last_pointer = re.compile(r"(?:^|,)\s*ptr\s+%([A-Za-z_.$][A-Za-z0-9_.$-]*)\s*$")
    events = []
    current_function = None
    for number, line in enumerate(ir.splitlines(), start=1):
        if line.lstrip().startswith("define "):
            assert current_function is None, (name, "nested LLVM function", number)
            current_function = number
        elif line.strip() == "}" and current_function is not None:
            current_function = None
        allocation = alloca.fullmatch(line)
        if allocation is not None:
            assert current_function is not None, (name, "token outside function", number)
            events.append((current_function, "alloca", allocation.group(1)))
        if "@ores_actor_i64_heap_scoped_" in line and "call " in line:
            matched = call.fullmatch(line)
            assert current_function is not None and matched is not None, (
                name, "malformed native ownership call", number, line)
            token = last_pointer.search(matched.group(2))
            assert token is not None, (
                name, "ownership call missing explicit token", number, line)
            operation = "new" if matched.group(1).endswith("_new") else "drop"
            assert ("call i32 @" in line) == (operation == "new"), (name, line)
            events.append((current_function, operation, token.group(1)))
    allocs = [(owner, token) for owner, kind, token in events if kind == "alloca"]
    assert len(allocs) == 2 and allocs[0][1] != allocs[1][1], (
        name, "expected two distinct three-word actor-native token allocas", allocs)
    owner, first = allocs[0]
    other_owner, second = allocs[1]
    assert owner == other_owner, (name, "owned tokens split across functions", allocs)
    expected = [
        (owner, "alloca", first),
        (owner, "new", first),
        (owner, "alloca", second),
        (owner, "new", second),
        (owner, "drop", second),
        (owner, "drop", first),
    ]
    assert events == expected, (
        name, "native owned tokens must be issued then dropped exactly once in LIFO order",
        events, expected)
    allocation_denials = 0
    for start, body in panic_exits:
        label = original_lines[start].split(":")[0]
        if label.startswith("init.denied"):
            assert body == [PANIC_CALL, "  ret void"], (name, body)
            continue
        # Handlers are straight-line code printed in lowering order, so tokens
        # issued above a panic exit are the ones live in it.
        above = "\n".join(ir.splitlines()[:start])
        live = [token for token in (first, second) if re.search(
            r"^\s*%[\w.$-]+ = call i32 @ores_actor_i64_heap_scoped_try_new\(.*ptr\s+%"
            + re.escape(token) + r"\)\s*$", above, re.M)]
        if label.startswith("alloc.denied"):
            allocation_denials += 1
            assert len(live) == allocation_denials, (name, label, live)
            live.pop()  # The failed allocation never initialized its output.
        dropped = []
        for line in body[:body.index(PANIC_CALL)]:
            matched = call.fullmatch(line)
            token = last_pointer.search(matched.group(2)) if matched else None
            assert token is not None and matched.group(1).endswith("_drop"), (
                name, "unexpected instruction in panic exit", line)
            dropped.append(token.group(1))
        assert dropped == live[::-1], (
            name, "panic exit must drop exactly the live tokens in LIFO order",
            dropped, live[::-1])
        assert [line.strip() for line in body[body.index(PANIC_CALL) + 1:]] == ["ret i64 0"], (
            name, "panic exit must return right after reporting", body)

    assert allocation_denials == 2, (name, "missing allocation failure exits")
    # The result of each allocation must decide, at once, between going on and
    # its failure exit.
    allocated = re.compile(r"^\s*(%[\w.$-]+) = call i32 @ores_actor_i64_heap_scoped_try_new\(")
    denied_exits = []
    for number, line in enumerate(original_lines):
        matched = allocated.match(line)
        if matched is None:
            continue
        test, branch = (original_lines[number + 1:] + ["", ""])[:2]
        compared = re.fullmatch(
            r"\s*(%[\w.$-]+) = icmp ne i32 " + re.escape(matched.group(1)) + r", 0", test)
        target = compared and re.fullmatch(
            r"\s*br i1 " + re.escape(compared.group(1))
            + r", label %(?!alloc\.denied)[\w.$-]+, label %(alloc\.denied[\w.$-]*)", branch)
        assert target, (name, "allocation result must select its failure exit", line, test, branch)
        denied_exits.append(target.group(1))
    assert denied_exits == [label for label in (
        original_lines[start].split(":")[0] for start, _ in panic_exits)
        if label.startswith("alloc.denied")], (name, "wrong allocation failure exit", denied_exits)

# Canonical source bytes are also pinned in oreslang-platform-conformance
# fixtures/mailbox-linearizability-v1/manifest.json. This pins the actual
# guest fixture being compiled; do not replace it with a host-only simulation.
_CANONICAL_ACTOR_GUEST_BLOBS = {
    "source-actor-send.ores": "204a2b83045dca1d89622b9b23ba36091c2d3666",
    "source-actor-interleaved-stop.ores": "dcdda720fac2e676f351b4518043367dd25dbaae",
    "source-actor-send-after-stop.ores": "ae2e9c860b74db943b62c295ae9e76653cfebbf2",
}

def require_canonical_actor_guest_blobs(fixtures):
    for name, expected_blob in _CANONICAL_ACTOR_GUEST_BLOBS.items():
        path = fixtures / name
        assert path.is_file() and not path.is_symlink(), (
            "source actor guest fixture must be a regular file", name)
        source = path.read_bytes()
        assert 0 < len(source) < 16384, ("invalid fixture size", name)
        marker = b"blob " + str(len(source)).encode("ascii") + bytes([0])
        actual = hashlib.sha1(marker + source).hexdigest()
        assert actual == expected_blob, (
            "portable actor fixture drift; update conformance review first",
            name, actual, expected_blob)

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--compiler", required=True)
    ap.add_argument("--clang", required=True)
    ap.add_argument("--root", required=True)
    ap.add_argument("--sanitize", action="store_true")
    ap.add_argument("--positive-case", help="One positive guest only; not a full-suite receipt")
    args = ap.parse_args()
    root = pathlib.Path(args.root)
    fixtures = root / "tests" / "fixtures"
    require_canonical_actor_guest_blobs(fixtures)
    runtime = root / "src" / "main" / "cpp" / "oreslang" / "runtime"
    source_dirs = root / "src" / "main" / "cpp"
    positives = [
        ("source-actor-spawn-stop.ores", 1, 0, None),
        ("source-actor-lazy-first-carrier.atto", 1, 2, 3),
        # Verify real compiled guest execution, not just IR text admission,
        # for all three source spellings of native instance on_message.
        ("source-actor-method-keyword.ores", 1, 2, 3),
        ("source-actor-bare-method.ores", 1, 2, 3),
        ("source-actor-inline-self.ores", 1, 0, None),
        ("source-actor-send.ores", 1, 2, 3),
        # An actor with no fields still gets one physical heap slot.
        ("source-actor-checked-id-v1/stateless.atto", 1, 2, 3),
        ("source-actor-grouped-empty.ores", 1, 2, 3),
        ("source-actor-typed-ref.ores", 1, 2, 3),
        ("source-actor-await-ready.ores", 1, 2, 3),
        ("source-actor-await-worker.ores", 1, 2, 3),
        ("source-actor-future-void-ready.ores", 1, 2, 3),
        ("source-actor-await-done.ores", 1, 0, None),
        ("source-actor-five-workers.ores", 5, 2, 3),
        ("source-actor-fifo-ten.ores", 1, 10, 2853116705),
        ("source-actor-counter-four-mailbox.ores", 2, None, None),
        ("source-actor-scoped-owned-i64.ores", 1, 8, 1004),
        ("source-actor-two-owned-heaps.ores", 2, 4, None),
        ("actor-logical-frame-aot-two-actors.atto", 2, 1, None),
        # Canonical .atto extension must execute through the same real compiler.
        ("source-actor-two-owned-heaps.atto", 2, 4, None),
        ("source-actor-interleaved-stop.ores", 2, None, None),
        ("source-actor-heap-turnover.ores", 3, None, None),
        ("source-actor-send-moved-value.ores", 1, 2, 3),
        ("source-actor-send-reborrow-then-move.ores", 1, 2, 3),
    ]
    negatives = {
        "source-actor-foreign-state-reject.atto": "E_STATE_ACCESS: an ActorRef",
        "source-actor-late-spawn-before-send-reject.atto": "actor message sent before spawn",
        "source-actor-late-spawn-missing-stop-reject.atto": "actor reference must be stopped",
        "source-actor-late-spawn-duplicate-reject.atto": "duplicate actor reference",
        "source-actor-late-spawn-await-reject.atto": "late actor spawn requires straight-line synchronous root actor bootstrap",
        "source-actor-pipe-unlowered-reject.ores":
            "NATIVE_ACTOR_PIPE_UNSUPPORTED: typed continuous pipe/rpipe requires guest port, mailbox, checked error completion and supervisor lowering",
        "source-actor-transform-pipe-unlowered-reject.ores":
            "native transform-pipe actor requires typed pipeline role and transport lowering",
        "source-actor-pipeline-bidirectional.ores":
            "native user-defined tagged enum requires ADT layout and constructor lowering",
        "source-actor-owned-unknown-initializer-reject.ores":
            "unknown parameter 'not_yet_declared'",
        "source-actor-owned-forward-reference-reject.ores":
            "unknown parameter 'second'",
        "source-actor-unflagged-owned.ores":
            "experimental owned int requires --experimental-owned-int",
        "source-actor-scoped-owned-escape-reject.ores":
            "native actor owned temporary return requires pure scalar expression",
        "source-actor-static-method-reject.ores": "static method is invalid",
        "source-actor-obsolete-method-reject.ores": "obsolete method introducer; use mtd",
        "source-actor-typed-field-reject.ores": "native final actor fields require typed field initialization and ownership lowering",
        "source-actor-spawn-missing-stop.ores": "actor reference must be stopped",
        "source-actor-typed-ref-mismatch.ores": "ActorRef<T> type mismatch",
        "source-actor-typed-ref-nonspawn.ores": "ActorRef<T> requires spawn initializer",
        # The integrated parser recognizes this name-first declaration and
        # rejects unsupported Future lowering at the semantic boundary.
        "source-future-typed-unimplemented.ores": "Future<T> requires native continuation lowering",
        # Independently exercise the type-first and pipeline admission boundaries.
        "source-future-unsupported-bool.ores": "Future<T> requires native continuation lowering",
        "source-future-int-without-pipeline.ores":
            "native Future<int> pipeline v1 requires at least one |> stage",
        "source-actor-await-unknown.ores": "await get_ready requires a live direct ActorRef receiver",
        "source-actor-await-get-done.ores": "actor effects after await get_done are unsupported",
        "source-actor-await-worker-twice.ores": "native source supports only one direct ActorRef lifecycle await",
        "source-actor-await-after-stop.ores": "await get_ready must precede post-await actor effects",
        "source-actor-await-non-hasfuture-scalar.ores": "await get_ready requires a live direct ActorRef receiver",
        "source-actor-future-void-unused.ores": "Future<void> readiness token must be awaited exactly once",
        "source-actor-future-void-wrong-name.ores": "native Future<void> await requires its declared readiness token",
        "source-actor-future-void-double-await.ores": "native source supports only one direct ActorRef lifecycle await",
        "source-actor-future-void-unspawned.ores": "Future<void> requires previously spawned ActorRef.get_ready",
        "source-actor-future-void-shadow.ores": "Future<void> readiness token shadows a live owner",
        "source-actor-future-void-duplicate.ores": "native source supports only one Future<void> readiness token",
        "source-actor-future-void-wrong-producer.ores": "expected 'get_ready'",
        "source-actor-future-void-send.ores": "unknown parameter",
        "source-actor-future-void-await-worker-instead.ores": "native Future<void> await requires its declared readiness token",
        "source-actor-future-void-await-again.ores": "native source supports only one direct ActorRef lifecycle await",
        "source-actor-spawn-double-stop.ores": "invalid or repeated actor stop",
        "source-actor-send-after-stop.ores": "actor message sent after stop",
        "source-actor-spawn-unknown.ores": "unknown actor type",
        "source-actor-spawn-unavailable-await.ores": "await get_ready requires one source actor without suspended locals",
        "source-actor-await-ready-impure-result.ores": "await get_ready requires side-effect-free scalar return",
        "source-actor-await-done-missing-stop.ores": "await get_done requires stop before await",
        "source-actor-await-done-effect-after.ores": "actor effects after await get_done are unsupported",
        "source-actor-await-done-impure-result.ores": "await get_done requires side-effect-free scalar return",
        "source-actor-await-two-lifecycle.ores": "native source supports only one direct ActorRef lifecycle await",
        "source-actor-await-spawn.ores": "native async/channel/select boundary unsupported",
        "source-actor-ref-local-shadow.ores": "scalar local shadows actor reference",
        "source-actor-spawn-escape.ores": "unknown parameter",
        "source-actor-send-missing-handler.ores": "native actor supports only on_message",
        "source-actor-send-unknown-ref.ores": "unknown actor message receiver",
        "source-actor-send-ref-as-payload.ores": "unknown parameter",
        "source-actor-send-after-take-reject.ores": "use of explicitly moved int",
        "source-actor-send-borrow-reject.ores": "borrowed reference may only be passed",
        "source-actor-send-return-after-take-reject.ores": "use of explicitly moved int",
        "source-actor-send-expression-after-take-reject.ores": "use of explicitly moved int",
        "source-actor-send-class-value-reject.ores": "ownership violation: class is non-Copy",
        # Native actor DATA is scalar i64 only. No owned array handle or
        # borrowed reference may be silently reinterpreted as a scalar
        # message until the typed buffer ABI and Sendable proof are lowered.
        "source-actor-send-owned-array-reject.ores":
            "native actor Array<T> DATA send requires typed owned-buffer mailbox lowering",
        "source-actor-send-borrowed-array-reject.ores":
            "native actor Array<T> DATA send requires typed owned-buffer mailbox lowering",
        "source-actor-send-unmoved-array-reject.ores":
            "native actor Array<T> DATA send requires typed owned-buffer mailbox lowering",
        # Mixed statement/send ordering is still outside the supported frontend/emitter profile.
        "source-actor-send-move-then-call-reject.ores": "source actor bootstrap requires zero-argument int main without early returns",
        "source-actor-send-move-then-send-reject.ores": "use of explicitly moved int",
        "source-actor-send-moved-class-field-reject.ores": "ownership violation: use-after-move class field",
        "source-actor-send-field-take-reject.ores": "ownership violation: use-after-move class field",
        # Explicitly refuse source contracts that need typed actor field
        # ownership or suspension-aware continuation lowering.
        "source-actor-final-group-field-reject.ores": "native final actor fields require typed field initialization and ownership lowering",
        "source-actor-suspend-method-reject.ores": "native suspends actor method requires continuation lowering",
        "source-actor-inline-self-duplicate.ores": "self is not an overload parameter",
        "source-actor-inline-self-duplicate-reversed.ores": "self is not an overload parameter",
        "source-actor-inline-self-trailing.ores": "receiver 'self' must be followed by a value parameter",
    }
    if args.positive_case:
        positives = [case for case in positives if case[0] == args.positive_case]
        if len(positives) != 1:
            ap.error("unknown positive guest case")
        negatives = {}
        print("SCOPED positive guest only:", args.positive_case, flush=True)
    for name, diagnostic in negatives.items():
        flags = ["--experimental-owned-int"] if (
            name.startswith("source-actor-scoped-owned-")
            or name.startswith("source-actor-owned-")
        ) else []
        result = run([args.compiler, *flags, str(fixtures / name)])
        assert result.returncode != 0 and diagnostic in result.stderr, (name, diagnostic, result.stderr)
        if name in {
            "source-actor-foreign-state-reject.atto",
            "source-future-typed-unimplemented.ores",
            "source-future-unsupported-bool.ores",
            "source-future-int-without-pipeline.ores",
            "source-actor-send-owned-array-reject.ores",
            "source-actor-send-borrowed-array-reject.ores",
            "source-actor-send-unmoved-array-reject.ores",
        }:
            # A crash with a matching diagnostic is not a semantic rejection.
            assert result.returncode == 1, ("semantic rejection must exit 1", name, result.returncode)
            assert "AddressSanitizer" not in result.stderr and "Segmentation fault" not in result.stderr, name
        assert not result.stdout.strip(), ("unsafe LLVM IR emitted for rejected source", name)
    print(f"PASS {len(negatives)} no-IR actor ownership and await boundary cases", flush=True)
    # Admission is intentionally negative until genuine native closure,
    # private abstract vtable, and ActorMail lowering is implemented.
    # A nonzero exit without a compiler diagnostic or with emitted LLVM IR
    # must not count as correct rejection.
    unsupported_capture_and_hooks = {
        "source-lex-allow-unsupported.ores": None,
        "source-nlex-deny-unsupported.ores": None,
        "source-nlex-critical-unsupported.ores": None,
        "source-private-abstract-unsupported.ores":
            "NATIVE_PRIVATE_ABSTRACT_UNSUPPORTED",
        "source-sealed-actor-receive-unsupported.ores":
            "native actor receive/private abstract slots unsupported",
        "source-actor-on-start-unsupported.ores":
            "native actor requires pub on_message(int)",
    }
    for name, expected_diagnostic in unsupported_capture_and_hooks.items():
        result = run([args.compiler, str(fixtures / name)])
        assert result.returncode == 1, (name, result.returncode, result.stderr)
        assert "oreslang-llvmc:" in result.stderr, (name, result.stderr)
        if expected_diagnostic:
            assert expected_diagnostic in result.stderr, (
                name, expected_diagnostic, result.stderr)
        assert not result.stdout.strip(), (
            "unimplemented capture or hook emitted partial LLVM IR", name, result.stdout)
    print(f"PASS {len(unsupported_capture_and_hooks)} scoped-capture / sealed-hook "
          "fail-closed source cases", flush=True)
    with tempfile.TemporaryDirectory(prefix="oreslang-native-source-actor-") as temp:
        for name, actors, count, last in positives:
            flags = ["--experimental-owned-int"] if name in {
                "source-actor-scoped-owned-i64.ores",
                "source-actor-two-owned-heaps.ores",
                "source-actor-two-owned-heaps.atto",
            } else []
            guest = run([args.compiler, *flags, str(fixtures / name)])
            assert guest.returncode == 0, (name, guest.stderr)
            assert guest.stdout.startswith("; ModuleID"), name
            # Every actor instance of a class shares one compiled handler,
            # whether or not the source spells the receiver.
            handlers = re.findall(
                r"^define [^\n]*@oreslang_actor_(\w+)_on_message\(", guest.stdout, re.M)
            assert handlers and len(handlers) == len(set(handlers)), (
                "instance count or self spelling duplicated method code", name, handlers)
            assert "@llvm.gcroot" not in guest.stdout, name
            assert "@llvm.experimental.gc.statepoint" not in guest.stdout, name
            assert 'gc "' not in guest.stdout, name
            assert "call i64 @oreslang_source_actor_spawn_id(" in guest.stdout, name
            assert "oreslang_source_actor_stop_id" in guest.stdout, name
            # These are executable LLVM AOT call sites, not just external declarations.
            for op in ("push", "store_i64", "load_i64", "pop"):
                symbol = f"call i32 @oreslang_source_actor_frame_{op}("
                assert symbol in guest.stdout, (name, "missing generated actor frame operation", symbol)
            if name not in {
                "source-actor-spawn-stop.ores",
                "source-actor-inline-self.ores",
                "source-actor-await-done.ores",
            }:
                assert "call void @oreslang_source_actor_send_id(" in guest.stdout, name
            if name in {
                "source-actor-scoped-owned-i64.ores",
                "source-actor-two-owned-heaps.ores",
                "source-actor-two-owned-heaps.atto",
            }:
                verify_native_owned_ir(guest.stdout, name)
            if name in {"source-actor-await-ready.ores",
                        "source-actor-await-worker.ores",
                        "source-actor-future-void-ready.ores"}:
                assert "oreslang_source_actor_await_ready_id" in guest.stdout, name
                assert "ready_continuation" in guest.stdout, name
                # A runtime declaration or source text alone is not an await:
                # require exactly one generated call to the CONTROL bridge.
                calls = [line for line in guest.stdout.splitlines()
                         if "call i64 @oreslang_source_actor_await_ready_id(" in line]
                assert len(calls) == 1, (name, "expected one guest await", calls)
            if name == "source-actor-await-done.ores":
                assert "oreslang_source_actor_request_stop_id" in guest.stdout, name
                assert "call i64 @oreslang_source_actor_await_done_id(" in guest.stdout, name
                assert "done_continuation" in guest.stdout, name
                assert "call void @oreslang_source_actor_request_stop_id(" in guest.stdout, name
            if name == "source-actor-heap-turnover.ores":
                spawns = [m.start() for m in re.finditer(
                    r"call i64 @oreslang_source_actor_spawn_id\(", guest.stdout)]
                stops = [m.start() for m in re.finditer(
                    r"call void @oreslang_source_actor_stop_id\(", guest.stdout)]
                assert len(spawns) == len(stops) == 3, (name, spawns, stops)
                assert spawns[0] < spawns[1] < stops[0] < spawns[2] < stops[1] < stops[2], (
                    name, "late spawn must follow physical stop, while sibling lives")
            if name == "source-actor-interleaved-stop.ores":
                # IR call ordering must reflect lexical source ordering.
                # Previous lowering grouped every send before every stop.
                first_stop = guest.stdout.find("call void @oreslang_source_actor_stop_id(")
                final_send = guest.stdout.rfind("call void @oreslang_source_actor_send_id(")
                assert 0 <= first_stop < final_send, (name, "source actor effects reordered")
            # Actor identity is now a by-value 64-bit incarnation ID,
            # never a malloc pointer. Unused declarations do not count:
            # real generated callsites MUST target the checked ABI.
            forbidden = (
                "call ptr @oreslang_source_actor_spawn(",
                "call void @oreslang_source_actor_stop(",
                "call void @oreslang_source_actor_send(",
                "call void @oreslang_source_actor_request_stop(",
                "call i64 @oreslang_source_actor_await_ready(",
                "call i64 @oreslang_source_actor_await_done(",
            )
            assert not any(x in guest.stdout for x in forbidden), (
                name, "legacy source actor pointer runtime callsite detected")
            assert "call i64 @ores_actor_i64_heap_field_read(" not in guest.stdout, name
            assert "call void @ores_actor_i64_heap_field_write(" not in guest.stdout, name
            if name == "source-actor-counter-four-mailbox.ores":
                for op in ("init", "read", "write"):
                    assert f"call i32 @ores_actor_i64_heap_field_try_{op}(" in guest.stdout, name
                assert guest.stdout.count(PANIC_CALL) >= 2, name
            ll = pathlib.Path(temp, name + ".ll")
            ll.parent.mkdir(parents=True, exist_ok=True)
            ll.write_text(guest.stdout)
            exe = pathlib.Path(temp, name + ".guest")
            flags = (["-O1", "-g", "-fno-omit-frame-pointer", "-fsanitize=address,undefined"]
                     if args.sanitize else ["-O1"])
            command = [
                args.clang, *flags, "-x", "ir", str(ll),
                "-x", "c", str(runtime / "ActorOwnedI64Heap.c"),
                str(runtime / "NativeActorScheduler.c"),
                str(runtime / "NativeOresVM.c"),
                str(runtime / "NativeActorFuture.c"),
                str(runtime / "SourceActorBootstrap.c"),
                str(runtime / "NativeActorLogicalFramesV1.c"),
                str(runtime / "NativeExecutionContextStore.c"),
                str(runtime / "NativeContinuationStore.c"),
                str(runtime / "NativeAwaitTraceBridge.c"),
                str(runtime / "NativeLogicalTrace.c"),
                "-std=c11", "-pthread", "-I", str(source_dirs),
                "-DORESLANG_SOURCE_ACTOR_TESTING", "-o", str(exe)
            ]
            linked = run(command)
            assert linked.returncode == 0, (name, linked.stderr)
            if sys.platform == "linux" and name == "source-actor-two-owned-heaps.ores":
                budget = fixtures / "actor-frame-budget.atto"
                source = budget.read_text()
                for literal, reason in [
                    ("@ActorFrameBudget(17)", "exceeds native actor frame limit"),
                    ("@ActorLifetimeFrameBudget(0)", "requires 1..64"),
                    ("@ActorLifetimeFrameBudget(65)", "requires 1..64"),
                    ("@ActorFrameBudget(1) @ActorFrameBudget(2)", "duplicate actor frame budget"),
                ]:
                    bad = pathlib.Path(temp, "invalid-budget.atto")
                    bad.write_text(source.replace("@ActorFrameBudget(0)", literal, 1))
                    denied = run([args.compiler, str(bad)])
                    assert denied.returncode == 1 and reason in denied.stderr and not denied.stdout.strip(), (
                        literal, denied.returncode, denied.stderr)
                compiled = run([args.compiler, str(budget)])
                assert compiled.returncode == 0, compiled.stderr
                assert compiled.stdout.count("call void @oreslang_source_actor_frame_configure(") == 2
                quota_ir = pathlib.Path(temp, "budget.ll")
                quota_ir.write_text(compiled.stdout)
                quota_exe = pathlib.Path(temp, "budget")
                quota = run([str(quota_ir) if part == str(ll) else part for part in command[:-2]] + [
                    str(root / "tests" / "generated_actor_frame_budget.c"),
                    "-Wl,--wrap=main", "-o", str(quota_exe)])
                assert quota.returncode == 0, quota.stderr
                marker = "GENERATED_FRAME_BUDGET_PASS panics=2 peer=42"
                for trial in range(20):
                    result = run([str(quota_exe)])
                    assert result.returncode == 0 and result.stdout.splitlines() == [marker], (
                        trial, result.returncode, result.stdout, result.stderr)
                    assert "runtime error:" not in result.stderr, result.stderr
                print(marker, "runs=20", flush=True)

                # Relink the exact same IR. Interpose only main and the drop observer.
                probe = pathlib.Path(temp, "generated-actor-heap-denial")
                injected = run(command[:-2] + [
                    str(root / "tests" / "generated_actor_heap_denial.c"),
                    "-Wl,--wrap=main", "-Wl,--wrap=ores_actor_i64_heap_scoped_drop",
                    "-o", str(probe)])
                assert injected.returncode == 0, injected.stderr
                proof = run([str(probe)])
                marker = "GENERATED_ACTOR_HEAP_DENIAL_PASS cases=5 sibling=42"
                assert proof.returncode == 0 and proof.stdout.splitlines() == [marker], (
                    name, proof.returncode, proof.stdout, proof.stderr)
                assert "runtime error:" not in proof.stderr, proof.stderr
                print(marker, flush=True)
            executed = run([str(exe)])
            expected_exit = 42 if name == "actor-logical-frame-aot-two-actors.atto" else 43
            assert executed.returncode == expected_exit, (name, executed.returncode, executed.stderr)
            vm_lines = [line for line in executed.stderr.splitlines()
                        if "SOURCE_ACTOR_VM_ROUTING_VERIFIED" in line]
            assert len(vm_lines) == 1, (name, vm_lines)
            parse_native_control_receipt(
                vm_lines[0], "SOURCE_ACTOR_VM_ROUTING_VERIFIED",
                {"domains": 4, "main": 1, "cold_carriers": 0, "root_slot": 63})
            assert len(vm_lines) == 1 and (
                "domains=4 main=1 cold_carriers=0" in vm_lines[0]), (
                name, vm_lines)
            first_carrier = [line for line in executed.stderr.splitlines()
                             if line.startswith("SOURCE_ACTOR_FIRST_CARRIER_READY ")]
            assert first_carrier == [
                "SOURCE_ACTOR_FIRST_CARRIER_READY main=1 shared=0 private=0 untrusted=0"
            ], (name, "source actor carrier not ready at publication", first_carrier)
            if name in {"source-actor-await-ready.ores",
                        "source-actor-await-worker.ores",
                        "source-actor-future-void-ready.ores"}:
                trace_lines = [line for line in executed.stderr.splitlines()
                               if "SOURCE_AWAIT_READY_TRACE_PASS" in line]
                assert len(trace_lines) == 1, (name, trace_lines)
                parse_native_control_receipt(
                    trace_lines[0], "SOURCE_AWAIT_READY_TRACE_PASS",
                    {"outcome": 2, "execution_id_persisted": 1,
                     "fresh_resume": 1, "root_slot": 63},
                    dynamic=("source_token",))
            if name == "source-actor-await-done.ores":
                trace_lines = [line for line in executed.stderr.splitlines()
                               if "SOURCE_AWAIT_DONE_TRACE_PASS" in line]
                assert len(trace_lines) == 1, (name, trace_lines)
                parse_native_control_receipt(
                    trace_lines[0], "SOURCE_AWAIT_DONE_TRACE_PASS",
                    {"terminal_ack": 1, "execution_id_persisted": 1,
                     "fresh_resume": 1, "root_slot": 63},
                    dynamic=("source_token",))
            lines = [line for line in executed.stderr.splitlines()
                     if "SOURCE_ACTOR_SPAWN_STOP_VERIFIED" in line]
            assert len(lines) == actors, (name, lines)
            receipts = [parse_actor_receipt(line) for line in lines]
            for i, receipt in enumerate(receipts):
                accepted = receipt["accepted"]
                processed = receipt["processed"]
                abandoned = receipt["abandoned"]
                observed_last = receipt["last"]
                expected_accepted = (
                    [1, 2][i]
                    if name == "source-actor-interleaved-stop.ores"
                    else [2, 2, 1][i] if name == "source-actor-heap-turnover.ores"
                    else [4, 2][i] if name == "source-actor-counter-four-mailbox.ores"
                    else count)
                assert accepted == expected_accepted, (
                    name, i, accepted, expected_accepted)
                assert 0 <= processed <= accepted, (name, i, processed, accepted)
                assert abandoned == accepted - processed, (
                    name, i, accepted, processed, abandoned)
                assert observed_last == expected_prefix_last(
                    name, i, processed), (
                    name, i, processed, observed_last)
            if name == "source-actor-heap-turnover.ores":
                group = [line for line in executed.stderr.splitlines()
                         if line.startswith("SOURCE_ACTOR_GROUP_VERIFIED ")]
                assert len(group) == 1 and "active=0" in group[0] and "peak=2 " in group[0], (
                    name, "two live actors maximum, all physically retired", group)
                assert all(r["failed"] == 0 and r["successful"] == r["processed"]
                           and r["failure_code"] == 0 for r in receipts), (name, receipts)
            if name in {"source-actor-two-owned-heaps.ores",
                "source-actor-two-owned-heaps.atto"}:
                assert [r["last"] for r in receipts] == [
                    expected_prefix_last(name, i, r["processed"])
                    for i, r in enumerate(receipts)
                ], (name, receipts)
            print("PASS native source actor:", name, "actors", actors, flush=True)
    print("PASS scoped positive guest" if args.positive_case else
          "PASS current-source actor lowering and physical heap reclamation")

if __name__ == "__main__":
    main()
