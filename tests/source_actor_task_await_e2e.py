#!/usr/bin/env python3
"""Compile Atto actor child/resume entries and execute their scheduler turns."""

import argparse
import re
from pathlib import Path
import subprocess
import tempfile


def run(command, timeout=35):
    try:
        result = subprocess.run(command, text=True, capture_output=True, timeout=timeout)
    except subprocess.TimeoutExpired as failure:
        raise RuntimeError(
            f"{command} timed out\nstdout: {failure.stdout!r}\nstderr: {failure.stderr!r}"
        ) from failure
    if result.returncode:
        raise RuntimeError(f"{command} exited {result.returncode}\n{result.stdout}\n{result.stderr}")
    return result


def check_socket_admission(compiler, fixture, scratch):
    source = fixture.read_text(encoding="utf-8")
    hosted_actor = source[source.index("define actor TcpReader"):source.index("define actor TcpDeadline")]
    candidate = scratch / "socket-admission.atto"
    cases = (
        (hosted_actor, ["--target=wasm32"], "NATIVE_HOST_SOCKET_TARGET_UNSUPPORTED"),
        (source.replace("suspends fnc on_message(mut NioConnection", "fnc on_message(mut NioConnection"),
         [], "NATIVE_HOST_SOCKET_SUSPENDS_REQUIRED"),
        (source.replace("mut NioConnection", "NioConnection"), [], "E_MUTABILITY"),
        (source.replace("mut NioConnection", "rebind NioConnection"), [], "expected 'int'"),
        (source.replace("  worker.send(19);",
                        "  const reader: ActorRef<TcpReader> = spawn TcpReader();\n  worker.send(19);"),
         [], "NATIVE_HOST_SOCKET_SPAWN_DENIED"),
        (source.replace("await socket.read_byte_async(30s)", "await 3.read_byte_async(30s)"),
         [], "expected 'socket'"),
        (source.replace("read_byte_async(30s)", "read_byte_async(18446744073709551615ns)"),
         [], "E_DURATION_RANGE"),
        (source.replace("val int received = await socket", "val int state = await socket"),
         [], "NATIVE_HOST_SOCKET_RESULT_BINDING"),
        (source.replace("return received + 1;", "return socket + 1;"),
         [], "NATIVE_HOST_SOCKET_RESULT_EXPRESSION"),
        (source.replace("return received + 1;", "return state + 1;"),
         [], "NATIVE_HOST_SOCKET_RESULT_EXPRESSION"),
        (source.replace("return received + 1;", "return received == 1;"),
         [], "NATIVE_HOST_SOCKET_RESULT_EXPRESSION"),
        (source.replace("return received + 1;", "return main();"),
         [], "NATIVE_HOST_SOCKET_RESULT_EXPRESSION"),
    )
    for text, options, diagnostic in cases:
        candidate.write_text(text, encoding="utf-8")
        rejected = subprocess.run([compiler, str(candidate), *options],
                                  text=True, capture_output=True, timeout=10)
        assert rejected.returncode != 0 and not rejected.stdout, rejected
        assert diagnostic in rejected.stderr, rejected.stderr


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--compiler", required=True)
    parser.add_argument("--clang", required=True)
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--profile", choices=("release", "sanitize"), required=True)
    args = parser.parse_args()
    if not __debug__:
        raise SystemExit("actor test assertions must be enabled")

    tests = args.root / "tests"
    cpp = args.root / "src/main/cpp"
    runtime = cpp / "oreslang/runtime"
    fixture = tests / "fixtures/source-actor-task-await-aot.atto"
    ir = run([args.compiler, str(fixture)]).stdout
    assert "call i64 @oreslang_source_actor_spawn_task_id(" in ir
    assert ir.count("call i64 @oreslang_source_actor_spawn_planned_task_id(") == 2
    assert "@oreslang_actor_Timed_task_steps = private constant" in ir
    assert "define i32 @oreslang_actor_Worker_task_body(" in ir
    assert "define i64 @oreslang_actor_Worker_task_resume(" in ir
    assert "define i32 @oreslang_actor_Overflow_task_body(" in ir
    assert "define i64 @oreslang_actor_TcpReader_spawn_host_read(i32" in ir
    assert "define internal i64 @oreslang_actor_TcpReader_read_resume(i64" in ir
    assert re.search(r"@oreslang_source_actor_spawn_host_read_id\([^\n]*i64 30000000000\)", ir)
    assert re.search(r"@oreslang_source_actor_spawn_host_read_id\([^\n]*i64 20000000\)", ir)
    assert "llvm.sadd.with.overflow.i64" in ir
    assert "oreslang_source_task_start" not in ir
    assert "llvm.gcroot" not in ir and "gc.statepoint" not in ir
    assert ir.count("define i32 @main(") == 1

    # Keep the compiler-generated program callable alongside the test's driver.
    ir = ir.replace("define i32 @main(", "define i32 @compiled_source_main(", 1)
    # Observe the immutable plans passed by the actual compiler-generated
    # main, then pass them unchanged to the production runtime.
    ir = ir.replace("@oreslang_source_actor_spawn_planned_task_id(", "@test_capture_compiled_task_plan(")
    sources = (
        "ActorOwnedI64Heap", "NativeActorScheduler", "NativeActorFuture",
        "NativeExecutionContextStore",
        "NativeContinuationStore", "NativeAwaitTraceBridge", "NativeLogicalTrace",
        "NativeStringRegion", "SourceActorStringIngress",
    )
    with tempfile.TemporaryDirectory(prefix="atto-actor-task-await-") as temp:
        check_socket_admission(args.compiler, fixture, Path(temp))
        llvm = Path(temp) / "guest.ll"
        guest = Path(temp) / "guest"
        llvm.write_text(ir, encoding="utf-8")
        flags = ["-O1", "-g", "-fno-omit-frame-pointer", "-fsanitize=address,undefined"]
        if args.profile == "release":
            flags = ["-O2"]
        # Rename the same definitions and call sites for Mach-O and ELF.
        # GNU ld's --wrap is unavailable on macOS.
        frame_hooks = tuple(f"ores_logical_frames_v1_{name}" for name in
                            ("begin", "push", "retain", "release"))
        vm_hooks = ("ores_native_vm_actor_reserve_wake", "ores_native_vm_try_schedule_task",
                    "ores_native_vm_retain_current_data")
        ready_hook = "ores_native_vm_actor_is_current_ready_wake"
        hook_objects = []
        for name, renames in (
            ("NativeActorLogicalFramesV1", [f"-D{fn}=__real_{fn}" for fn in frame_hooks]),
            ("NativeOresVM", [f"-D{fn}=__real_{fn}" for fn in vm_hooks] +
             [f"-D{ready_hook}=test_real_actor_is_current_ready_wake"]),
            ("SourceActorBootstrap", [f"-D{fn}=__wrap_{fn}" for fn in frame_hooks + vm_hooks]),
        ):
            obj = Path(temp) / (name + ".o")
            run([args.clang, *flags, *renames, "-c", str(runtime / (name + ".c")),
                 "-std=c11", "-pthread", "-I", str(cpp),
                 "-DORESLANG_SOURCE_ACTOR_TESTING", "-o", str(obj)], timeout=180)
            hook_objects.append(str(obj))
        run([
            args.clang, *flags, *hook_objects, "-x", "ir", str(llvm), "-x", "c",
            str(tests / "source_actor_task_await_driver.c"),
            *(str(runtime / (name + ".c")) for name in sources),
            "-std=c11", "-pthread", "-I", str(cpp),
            "-DORESLANG_SOURCE_ACTOR_TESTING",
            "-o", str(guest),
        ], timeout=180)
        output = run([str(guest)])
        assert output.stdout.count("SUSPENDED_FRAME_BUDGET_PASS frames=2 timers=4 denied_pins=0 peer=42") == 1
        assert "runtime error:" not in output.stderr, output.stderr
        assert "COMPILED_TASK_ROLLBACK_PASS stages=6" in output.stdout
        assert output.stdout.count("COMPILED_TASK_COHORT_REUSE_PASS actors=24 pins=48") == 1
        aggregate = re.findall(
            r"^COMPILED_TASK_FRAME_PIN_PASS acquired=([1-9][0-9]*) released=([1-9][0-9]*)$",
            output.stdout, re.M,
        )
        identity = re.findall(
            r"^COMPILED_TASK_AFFINE_PIN_PASS unique=([1-9][0-9]*) settled=([1-9][0-9]*) outstanding=0$",
            output.stdout, re.M,
        )
        assert len(aggregate) == 1 and identity == aggregate, (aggregate, identity)
        assert aggregate[0][0] == aggregate[0][1]
        assert "compiled actor TASK/WAKE verified" in output.stdout
        assert "compiled actor timer, cooperation and STOP verified" in output.stdout
        assert "compiled actor revoked WAKE cleanup verified" in output.stdout
        assert output.stdout.count("COMPILED_TASK_STOP_PEER_PASS") == 1
        assert output.stdout.count("COMPILED_ACTOR_TCP_DEADLINE_STOP_PASS") == 1
        assert output.stdout.count("COMPILED_ACTOR_TCP_POST_AWAIT_SCALAR_PASS") == 1
        assert output.stdout.count("COMPILED_ACTOR_TCP_RETIRED_TICKET_REPLAY_PASS") == 1
        assert "accepted=2 processed=0 abandoned=2" in output.stderr
        assert "accepted=2 processed=2 abandoned=0 last=42 successful=2 failed=0" in output.stderr
        print(output.stdout, end="")


if __name__ == "__main__":
    main()
