#!/usr/bin/env python3
"""Bounded differential execution of emitted IR helpers (Linux x86-64, host only)."""
import argparse
import ctypes as C
from collections import deque
from pathlib import Path
import platform
import subprocess as S
import tempfile

WRAPPERS = """
define i8 @probe_send(ptr %ring, i64 %cap, i64 %value) {
  %s = call i8 @try_send(ptr %ring, i64 %cap, i64 %value)
  ret i8 %s
}
define i8 @probe_read(ptr %ring, i64 %cap, ptr %out) {
  %r = call { i8, i64 } @try_read(ptr %ring, i64 %cap)
  %s = extractvalue { i8, i64 } %r, 0
  %v = extractvalue { i8, i64 } %r, 1
  store i64 %v, ptr %out, align 8
  ret i8 %s
}
define void @probe_close(ptr %ring) {
  call void @close_ring(ptr %ring)
  ret void
}
"""


class Ring(C.Structure):
    _fields_ = [
        ("values", C.c_int64 * 16), ("head", C.c_uint64),
        ("tail", C.c_uint64), ("count", C.c_uint64), ("closed", C.c_uint8),
    ]


def explore(lib, cap):
    send, read, close = lib.probe_send, lib.probe_read, lib.probe_close
    send.argtypes, send.restype = [C.POINTER(Ring), C.c_uint64, C.c_int64], C.c_uint8
    read.argtypes, read.restype = [
        C.POINTER(Ring), C.c_uint64, C.POINTER(C.c_int64),
    ], C.c_uint8
    close.argtypes, close.restype = [C.POINTER(Ring)], None
    initial = bytes(Ring())
    queue = deque([(initial, (), False)])
    seen = {initial}
    transitions = 0
    outcomes = set()
    while queue:
        raw, expected, closed = queue.popleft()
        for event in ("close", "read", -1, 0, 1):
            r = Ring.from_buffer_copy(raw)
            q, c = expected, closed
            if event == "close":
                close(C.byref(r))
                c = True
                outcomes.add(("close", 0))
            elif event == "read":
                v = C.c_int64(999)
                actual = read(C.byref(r), cap, C.byref(v))
                status = 0 if q else 2 if c else 1
                assert (actual, v.value) == (status, q[0] if q else 0)
                outcomes.add(("read", actual))
                if q:
                    q = q[1:]
                else:
                    assert bytes(r) == raw
            else:
                actual = send(C.byref(r), cap, event)
                status = 2 if c else 1 if len(q) == cap else 0
                assert actual == status
                outcomes.add(("send", actual))
                if status == 0:
                    q += (event,)
                else:
                    assert bytes(r) == raw
            assert r.head < cap and r.tail < cap and r.count == len(q)
            assert r.tail == (r.head + r.count) % cap and bool(r.closed) == c
            assert tuple(r.values[(r.head + i) % cap] for i in range(r.count)) == q
            assert all(v == 0 for v in r.values[cap:])
            transitions += 1
            b = bytes(r)
            if b not in seen:
                seen.add(b)
                queue.append((b, q, c))
    assert outcomes == {
        ("close", 0), ("read", 0), ("read", 1), ("read", 2),
        ("send", 0), ("send", 1), ("send", 2),
    }
    return len(seen), transitions


def all_capacity_shapes(lib):
    """Enumerate valid ring shapes, including stale cells, at every capacity.

    This complements reachable-state exploration; fabricated states are only
    valid sequential ring representations, not a production ownership proof.
    """
    send, read, close = lib.probe_send, lib.probe_read, lib.probe_close
    send.argtypes, send.restype = [C.POINTER(Ring), C.c_uint64, C.c_int64], C.c_uint8
    read.argtypes, read.restype = [
        C.POINTER(Ring), C.c_uint64, C.POINTER(C.c_int64),
    ], C.c_uint8
    close.argtypes, close.restype = [C.POINTER(Ring)], None
    states = transitions = 0
    edge = (-9223372036854775808, 0, 9223372036854775807)
    for cap in range(1, 17):
        for head in range(cap):
            for count in range(cap + 1):
                for closed in (False, True):
                    original = Ring()
                    original.head = head
                    original.tail = (head + count) % cap
                    original.count = count
                    original.closed = closed
                    # Distinct slot payloads detect incorrect offset/wrap even
                    # when the logical queue is full; unused slots remain zero.
                    for i in range(cap):
                        original.values[i] = edge[i] if i < len(edge) else i
                    raw = bytes(original)
                    q = tuple(original.values[(head + i) % cap] for i in range(count))
                    states += 1
                    for event in ("close", "read", *edge):
                        r = Ring.from_buffer_copy(raw)
                        expected = Ring.from_buffer_copy(raw)
                        if event == "close":
                            close(C.byref(r))
                            expected.closed = True
                        elif event == "read":
                            out = C.c_int64(99)
                            status = read(C.byref(r), cap, C.byref(out))
                            assert (status, out.value) == (
                                0 if q else 2 if closed else 1, q[0] if q else 0,
                            )
                            if q:
                                expected.head = (head + 1) % cap
                                expected.count -= 1
                        else:
                            status = send(C.byref(r), cap, event)
                            wanted = 2 if closed else 1 if count == cap else 0
                            assert status == wanted
                            if wanted == 0:
                                expected.values[original.tail] = event
                                expected.tail = (original.tail + 1) % cap
                                expected.count += 1
                        assert bytes(r) == bytes(expected), (cap, head, count, closed, event)
                        transitions += 1
    assert (states, transitions) == (3264, 16320)
    return states, transitions


def main():
    if not __debug__:
        raise RuntimeError("assertions must be enabled")
    if platform.system() != "Linux" or platform.machine() != "x86_64":
        raise RuntimeError("this host ABI probe requires Linux x86-64")
    assert C.sizeof(Ring) == 160 and Ring.closed.offset == 152
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--compiler", required=True, type=Path)
    p.add_argument("--verifier", choices=("llvm-tools", "llvmlite"), default="llvm-tools")
    args = p.parse_args()
    compiler = args.compiler.resolve(strict=True)
    with tempfile.TemporaryDirectory() as d:
        d = Path(d)
        src = d / "probe.atto"
        src.write_text("pub suspends fnc main(): int using io, suspend { return 42; }\n")
        ir = S.check_output([str(compiler), "--local-scalar-channel-ir-v1", str(src)]).decode()
        ll = d / "probe.ll"
        ll.write_text(ir + WRAPPERS)
        if args.verifier == "llvmlite":
            import llvmlite.binding as llvm
            llvm.parse_assembly(ll.read_text()).verify()
        else:
            S.run(["llvm-as", str(ll), "-o", str(d / "probe.bc")], check=True)
            S.run(["opt", "-passes=verify", "-disable-output", str(d / "probe.bc")], check=True)
        for opt in ("-O0", "-O2"):
            so = d / f"probe{opt}.so"
            S.run(["clang", "-Wno-override-module", opt, "-shared", "-fPIC",
                   str(ll), "-o", str(so)], check=True)
            lib = C.CDLL(str(so))
            expected = [(12, 60), (108, 540), (648, 3240), (3240, 16200)]
            for cap, oracle in enumerate(expected, 1):
                observed = explore(lib, cap)
                assert observed == oracle, (opt, cap, observed)
                print(f"DIRECT_IR_FIFO_REFINEMENT_PASS {opt} capacity={cap} "
                      f"states={observed[0]} transitions={observed[1]}", flush=True)
            shapes = all_capacity_shapes(lib)
            print(f"DIRECT_IR_ALL_CAPACITY_SHAPES_PASS {opt} states={shapes[0]} transitions={shapes[1]}", flush=True)
        print("DIRECT_IR_FIFO_REFINEMENT_PASS states_per_opt=4008 transitions_total=40080 HOST_ONLY")
        print("DIRECT_IR_ALL_CAPACITY_SHAPES_PASS states_per_opt=3264 transitions_total=32640 HOST_ONLY")


if __name__ == "__main__":
    main()
