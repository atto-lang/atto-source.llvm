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
        print("DIRECT_IR_FIFO_REFINEMENT_PASS states_per_opt=4008 transitions_total=40080 HOST_ONLY")


if __name__ == "__main__":
    main()
