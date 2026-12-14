#!/usr/bin/env python3
"""Real Oreslang source -> LLVM -> Clang -> native actor scheduler regression."""
import argparse
import pathlib
import re
import hashlib
import subprocess
import tempfile

# Every safety assertion below is part of the CI gate: never silently remove it.
if not __debug__:
    raise SystemExit("source actor execution gate forbids optimized Python (-O)")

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
    if name == "source-actor-two-owned-heaps.ores":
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
    return sum([1, 2][:processed])

def parse_actor_receipt(line):
    """Strictly parse the complete current native stop receipt."""
    parts = line.split()
    marker = "SOURCE_ACTOR_SPAWN_STOP_VERIFIED"
    assert parts and parts[0] == marker, ("missing actor receipt marker", line)
    expected = {
        "constructor_on_worker", "released", "ready",
        "accepted", "processed", "abandoned", "last",
        # Failed-receive accounting (#1819): turns that completed, turns
        # that failed, and the last typed failure code.
        "successful", "failed", "failure_code",
    }
    fields = {}
    for field in parts[1:]:
        key, sep, value = field.partition("=")
        assert sep and key in expected and key not in fields, (
            "invalid actor receipt field", field)
        signed = key == "last" and value.startswith("-")
        digits = value[1:] if signed else value
        assert digits and digits.isascii() and digits.isdecimal(), (
            "invalid integer actor receipt", field)
        fields[key] = int(value)
    assert set(fields) == expected, ("missing actor receipt fields", fields)
    assert fields["released"] == 1, ("native actor release not verified", fields)
    assert fields["constructor_on_worker"] in (0, 1), fields
    assert fields["ready"] in (0, 1), ("invalid readiness receipt", fields)
    # Immediate stop can win before initialization begins. It must never
    # claim readiness or execute DATA in that canceled startup incarnation.
    if fields["constructor_on_worker"] == 0:
        assert fields["ready"] == fields["processed"] == fields["last"] == 0, fields
    return fields


# Canonical source bytes are also pinned in oreslang-platform-conformance
# fixtures/mailbox-linearizability-v1/manifest.json. This pins the actual
# guest fixture being compiled; do not replace it with a host-only simulation.
_CANONICAL_ACTOR_GUEST_BLOBS = {
    "source-actor-send.ores": "3050260bd65b019a2b00191fba9086971409511b",
    "source-actor-interleaved-stop.ores": "c7488835f34e926dfa4c8766c8917301fe84da09",
    "source-actor-send-after-stop.ores": "ba046cb355fd16d9b5f6f7b39ace45356ef497db",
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
        ("source-actor-send.ores", 1, 2, 3),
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
        ("source-actor-interleaved-stop.ores", 2, None, None),
        ("source-actor-heap-turnover.ores", 3, None, None),
        ("source-actor-retire-replacement.ores", 4, None, None),
        ("source-actor-send-moved-value.ores", 1, 2, 3),
        ("source-actor-send-reborrow-then-move.ores", 1, 2, 3),
    ]
    negatives = {
        "source-actor-late-spawn-before-send-reject.atto": "actor message sent before spawn",
        "source-actor-late-spawn-missing-stop-reject.atto": "actor reference must be stopped",
        "source-actor-late-spawn-duplicate-reject.atto": "duplicate actor reference",
        "source-actor-late-spawn-await-reject.atto": "late actor spawn requires straight-line synchronous root actor bootstrap",
        "source-actor-pipe-unlowered-reject.ores":
            "NATIVE_ACTOR_PIPE_UNSUPPORTED: typed actor pipe requires guest port, mailbox and supervisor lowering",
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
        "source-actor-typed-field-reject.ores": "native final actor fields require typed field initialization and ownership lowering",
        "source-actor-spawn-missing-stop.ores": "actor reference must be stopped",
        "source-actor-typed-ref-mismatch.ores": "ActorRef<T> type mismatch",
        "source-actor-typed-ref-nonspawn.ores": "ActorRef<T> requires spawn initializer",
        "source-future-typed-unimplemented.ores": "Future<T> requires native continuation lowering",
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
        "source-actor-send-moved-class-field-reject.ores": "ownership violation: use-after-move class field",
        "source-actor-send-field-take-reject.ores": "ownership violation: use-after-move class field",
        # Explicitly refuse source contracts that need typed actor field
        # ownership or suspension-aware continuation lowering.
        "source-actor-final-group-field-reject.ores": "native final actor fields require typed field initialization and ownership lowering",
        "source-actor-suspend-method-reject.ores": "native suspends actor method requires continuation lowering",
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
            "source-actor-send-owned-array-reject.ores",
            "source-actor-send-borrowed-array-reject.ores",
            "source-actor-send-unmoved-array-reject.ores",
        }:
            # A crash with a matching diagnostic is not a semantic rejection.
            assert result.returncode == 1, ("buffer payload reject must exit 1", name, result.returncode)
            assert "AddressSanitizer" not in result.stderr and "Segmentation fault" not in result.stderr, name
        assert not result.stdout.strip(), ("unsafe LLVM IR emitted for rejected source", name)
    print(f"PASS {len(negatives)} no-IR actor ownership and await boundary cases", flush=True)
    with tempfile.TemporaryDirectory(prefix="oreslang-native-source-actor-") as temp:
        for name, actors, count, last in positives:
            flags = ["--experimental-owned-int"] if name in {
                "source-actor-scoped-owned-i64.ores",
                "source-actor-two-owned-heaps.ores",
            } else []
            guest = run([args.compiler, *flags, str(fixtures / name)])
            assert guest.returncode == 0, (name, guest.stderr)
            assert guest.stdout.startswith("; ModuleID"), name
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
                "source-actor-await-done.ores",
            }:
                assert "oreslang_source_actor_send" in guest.stdout, name
            if name == "source-actor-retire-replacement.ores":
                # The source program's precise actor effect trace must survive
                # lowering. Grouping spawns/sends before stop breaks the
                # lifetime boundary and can mask recycled-heap aliasing.
                import re
                operations = [
                    match.group(1)
                    for line in guest.stdout.splitlines()
                    if (match := re.search(
                        r"\bcall\b.*@oreslang_source_actor_(spawn|send|stop)\(",
                        line
                    ))
                ]
                assert operations == [
                    "spawn", "spawn", "send", "send", "stop",
                    "spawn", "send", "send", "stop",
                    "spawn", "send", "stop", "stop",
                ], (name, "source effect order changed", operations)
                assert "call void @oreslang_source_actor_send_id(" in guest.stdout, name
            if name in {
                "source-actor-scoped-owned-i64.ores",
                "source-actor-two-owned-heaps.ores",
            }:
                assert guest.stdout.count(
                    "call void @ores_actor_i64_heap_scoped_new(") == 2, name
                assert guest.stdout.count(
                    "call void @ores_actor_i64_heap_scoped_drop(") == 2, name
                # One actor-native heap for the retained field plus two
                # reusable temporary slots. Immediate stop may abandon queued
                # DATA, so runtime repeat-turn proof belongs to dedicated host
                # tests; this source gate pins the generated bounded reserve.
                assert "i64 3" in guest.stdout, (
                    name, "actor heap needs bounded local slot reserve")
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
            ll = pathlib.Path(temp, name + ".ll")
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
            executed = run([str(exe)])
            expected_exit = 42 if name == "actor-logical-frame-aot-two-actors.atto" else 43
            assert executed.returncode == expected_exit, (name, executed.returncode, executed.stderr)
            vm_lines = [line for line in executed.stderr.splitlines()
                        if "SOURCE_ACTOR_VM_ROUTING_VERIFIED" in line]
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
                assert "execution_id_persisted=1 fresh_resume=1 root_slot=63" in trace_lines[0], trace_lines[0]
            if name == "source-actor-await-done.ores":
                trace_lines = [line for line in executed.stderr.splitlines()
                               if "SOURCE_AWAIT_DONE_TRACE_PASS" in line]
                assert len(trace_lines) == 1, (name, trace_lines)
                assert "terminal_ack=1 execution_id_persisted=1 fresh_resume=1 root_slot=63" in trace_lines[0], trace_lines[0]
            lines = [line for line in executed.stderr.splitlines()
                     if "SOURCE_ACTOR_SPAWN_STOP_VERIFIED" in line]
            assert len(lines) == actors, (name, lines)
            # The native bootstrap must finish physical group reclamation
            # after every compiled guest actor has reached STOP.
            reclaimed = [line for line in executed.stderr.splitlines()
                         if "SOURCE_ACTOR_GROUP_VERIFIED" in line]
            assert len(reclaimed) == 1, (name, reclaimed)
            assert f"active=0 slots={actors}" in reclaimed[0], (name, reclaimed)
            for i, line in enumerate(lines):
                assert "constructor_on_worker=1 released=1" in line, line
                if name == "source-actor-interleaved-stop.ores":
                    expected = [(1, 1), (2, 7)][i]
                    assert f"processed={expected[0]}" in line, line
                    assert f"last={expected[1]}" in line, line
                elif name == "source-actor-heap-turnover.ores":
                    # A is physically retired while B is still live. C must
                    # initialize independently; neither B nor C can inherit A's
                    # native actor-owned state.
                    expected = [(2, 10), (2, 102), (1, 5)][i]
                    assert f"processed={expected[0]}" in line, line
                    assert f"last={expected[1]}" in line, line
                elif name == "source-actor-retire-replacement.ores":
                    # A's state has been reclaimed before C is born. C's stop
                    # must not corrupt still-live B, and D begins with zero.
                    expected = [(1, 9), (1, 1), (2, 30), (1, 7)][i]
                    assert f"processed={expected[0]}" in line, line
                    assert f"last={expected[1]}" in line, line
                else:
                    assert f"processed={count}" in line, line
                    if last is not None:
                        assert f"last={last}" in line, line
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
            if name == "source-actor-two-owned-heaps.ores":
                assert [r["last"] for r in receipts] == [
                    expected_prefix_last(name, i, r["processed"])
                    for i, r in enumerate(receipts)
                ], (name, receipts)
            print("PASS native source actor:", name, "actors", actors, flush=True)
    print("PASS scoped positive guest" if args.positive_case else
          "PASS current-source actor lowering and physical heap reclamation")

if __name__ == "__main__":
    main()
