//! Actual .atto -> LLVM -> Clang -> native scheduler acceptance driver.
use crate::{require, run, stderr, stdout, TempDir};
use std::{
    fs,
    path::Path,
    process::{Command, Output, Stdio},
    thread,
    time::{Duration, Instant},
};

fn execute_bounded(command: &mut Command, prefix: &Path) -> Result<Output, String> {
    let out_path = prefix.with_extension("stdout");
    let err_path = prefix.with_extension("stderr");
    let out_file = fs::File::create(&out_path).map_err(|e| e.to_string())?;
    let err_file = fs::File::create(&err_path).map_err(|e| e.to_string())?;
    let mut child = command
        .stdout(Stdio::from(out_file))
        .stderr(Stdio::from(err_file))
        .spawn()
        .map_err(|e| e.to_string())?;
    let start = Instant::now();
    let status = loop {
        if let Some(status) = child.try_wait().map_err(|e| e.to_string())? {
            break status;
        }
        if start.elapsed() >= Duration::from_secs(30) {
            let _ = child.kill();
            let _ = child.wait();
            return Err(format!(
                "native execution timed out: {:?}\n{}",
                command,
                fs::read_to_string(&err_path).unwrap_or_default()
            ));
        }
        thread::sleep(Duration::from_millis(5));
    };
    Ok(Output {
        status,
        stdout: fs::read(out_path).map_err(|e| e.to_string())?,
        stderr: fs::read(err_path).map_err(|e| e.to_string())?,
    })
}

// Native stop receipts are evidence only after complete schema and accounting
// validation. Do not accept substring matches or duplicate fields.
fn stop_receipt(line: &str) -> Result<(u64, i64, u64, u64, u64), String> {
    let mut words = line.split_ascii_whitespace();
    require(words.next() == Some("SOURCE_ACTOR_SPAWN_STOP_VERIFIED"),
        "invalid stop receipt marker")?;
    let mut fields = std::collections::BTreeMap::new();
    for word in words {
        let (key, value) = word.split_once('=').ok_or("invalid stop receipt field")?;
        require(matches!(key, "constructor_on_worker" | "released" | "ready" |
            "accepted" | "processed" | "abandoned" | "last" | "successful" | "failed" | "failure_code") &&
            fields.insert(key, value).is_none(), "unknown or duplicate stop field")?;
    }
    require(fields.len() == 10, "incomplete stop receipt")?;
    let unsigned = |key: &str| -> Result<u64, String> {
        let value = fields.get(key).ok_or("missing stop field")?;
        let n = value.parse::<u64>().map_err(|_| "invalid stop counter")?;
        require(n.to_string() == *value, "noncanonical stop counter")?;
        Ok(n)
    };
    let raw = fields.get("last").ok_or("missing last result")?;
    let last = raw.parse::<i64>().map_err(|_| "invalid last result")?;
    require(last.to_string() == *raw, "noncanonical last result")?;
    let accepted = unsigned("accepted")?;
    let processed = unsigned("processed")?;
    let abandoned = unsigned("abandoned")?;
    require(unsigned("constructor_on_worker")? == 1 && unsigned("ready")? == 1 &&
        unsigned("released")? == 1, "actor startup or release not verified")?;
    require(processed.checked_add(abandoned) == Some(accepted) && abandoned == 0,
        "invalid terminal message accounting")?;
    let successful = unsigned("successful")?;
    let failed = unsigned("failed")?;
    let failure_code = unsigned("failure_code")?;
    require(successful.checked_add(failed) == Some(processed) &&
        ((failure_code == 0) == (failed == 0)), "invalid guest settlement accounting")?;
    Ok((processed, last, successful, failed, failure_code))
}

// All fields in frame/VM receipts are nonnegative for this execution profile.
// Parse canonical u64 values, rejecting duplicate, missing and unknown keys.
fn unsigned_receipt<const N: usize>(line: &str, marker: &str,
    keys: [&str; N]) -> Result<[u64; N], String> {
    let mut words = line.split_ascii_whitespace();
    require(words.next() == Some(marker), "invalid receipt marker")?;
    let mut values = [0; N];
    let mut seen = [false; N];
    for word in words {
        let (key, value) = word.split_once('=').ok_or("invalid receipt field")?;
        let index = keys.iter().position(|k| *k == key).ok_or("unknown receipt field")?;
        require(!seen[index], "duplicate receipt field")?;
        let number = value.parse::<u64>().map_err(|_| "invalid receipt integer")?;
        require(number.to_string() == value, "noncanonical receipt integer")?;
        seen[index] = true;
        values[index] = number;
    }
    require(seen.iter().all(|b| *b), "incomplete receipt")?;
    Ok(values)
}

fn verify_frame_vm(frame: &str, vm: &str, expected_error: u64) -> Result<u64, String> {
    let [actor, bytes, high_water, _slot_calls, released] = unsigned_receipt(
        frame, "SOURCE_ACTOR_FRAME_RETIRE_VERIFIED",
        ["actor", "bytes", "high_water", "slot_calls", "released"])?;
    let [vm_actor, steps, _tail, _non_tail, peak, checkpoints, error] =
        unsigned_receipt(vm, "SOURCE_ACTOR_SCALAR_VM_VERIFIED",
            ["actor", "steps", "tail_calls", "non_tail_calls", "peak_frames",
             "checkpoints", "error"])?;
    require(actor != 0 && vm_actor == actor, "mismatched actor receipts")?;
    require(bytes == 65536 && high_water <= 32 && released == 1,
        "frame retirement not verified")?;
    require(steps > 0 && peak > 0 && peak <= 64 && checkpoints <= steps / 256 &&
        error == expected_error && (expected_error != 1 || peak == 64),
        "unexpected actor VM outcome")?;
    Ok(actor)
}

#[cfg(test)]
mod receipt_tests {
    #[test]
    fn frame_and_vm_receipts_bind_same_actor() {
        use super::verify_frame_vm;
        let f = "SOURCE_ACTOR_FRAME_RETIRE_VERIFIED actor=42 bytes=65536 high_water=32 slot_calls=2 released=1";
        let v = "SOURCE_ACTOR_SCALAR_VM_VERIFIED actor=42 steps=512 tail_calls=0 non_tail_calls=63 peak_frames=64 checkpoints=2 error=1";
        assert_eq!(verify_frame_vm(f, v, 1).unwrap(), 42);
        for (old, new) in [("actor=42", "actor=43"), ("bytes=65536", "bytes=65535"),
            ("high_water=32", "high_water=33"), ("released=1", "released=0"),
            ("released=1", "released=1 released=0"), ("slot_calls=2", "")] {
            assert!(verify_frame_vm(&f.replace(old, new), v, 1).is_err());
        }
        for (old, new) in [("actor=42", "actor=0"), ("steps=512", "steps=0"),
            ("peak_frames=64", "peak_frames=63"), ("checkpoints=2", "checkpoints=3"),
            ("error=1", "error=0"), ("error=1", "error=01"),
            ("error=1", "error=0 error=1"), ("tail_calls=0", "unknown=0")] {
            assert!(verify_frame_vm(f, &v.replace(old, new), 1).is_err());
        }
        assert!(verify_frame_vm(f, v, 0).is_err());
    }


    use super::stop_receipt;
    const GOOD: &str = "SOURCE_ACTOR_SPAWN_STOP_VERIFIED constructor_on_worker=1 released=1 ready=1 accepted=2 processed=2 abandoned=0 last=9 successful=2 failed=0 failure_code=0";

    #[test]
    fn admits_complete_canonical_receipt_only() {
        assert_eq!(stop_receipt(GOOD).unwrap(), (2, 9, 2, 0, 0));
        assert_eq!(stop_receipt(&GOOD.replace("last=9", "last=-9")).unwrap(), (2, -9, 2, 0, 0));
        for (old, new) in [
            ("successful=2", "successful=1"), ("failed=0", "failed=1"),
            ("failure_code=0", "failure_code=1"), ("successful=2", ""),
            ("ready=1", "ready=0"), ("released=1", "released=0"),
            ("constructor_on_worker=1", "constructor_on_worker=0"),
            ("accepted=2", "accepted=3"), ("processed=2", "processed=3"),
            ("accepted=2", "accepted=02"), ("last=9", "last=+9"),
            ("last=9", "last=-0"), ("abandoned=0", "abandoned=1"),
            ("accepted=2", "accepted=18446744073709551616"),
            ("last=9", "last=9223372036854775808"),
            ("last=9", ""), ("last=9", "other=9"),
            ("last=9", "last=9 last=9"),
            ("released=1", "released=1 released=0"),
        ] {
            assert!(stop_receipt(&GOOD.replace(old, new)).is_err(), "{old} -> {new}");
        }
        assert!(stop_receipt(&GOOD.replace("accepted=2 processed=2 abandoned=0",
            "accepted=0 processed=18446744073709551615 abandoned=1")).is_err());
    }
}

pub fn run_cases(compiler: &Path, clang: &Path, root: &Path) -> Result<(), String> {
    let temp = TempDir::new("atto-actor-isolation-").map_err(|e| e.to_string())?;
    let fixture = root.join("tests/fixtures/atto-actor-scalar-nontail-overflow.atto");
    let compiled = run(compiler, [fixture.as_os_str()])?;
    require(compiled.status.success(), stderr(&compiled))?;
    let ir = stdout(&compiled);
    let entry = "define i32 @main()";
    require(ir.matches(entry).count() == 1, "expected one OS entrypoint")?;
    require(
        ir.contains("call i64 @oreslang_source_actor_scalar_vm_execute")
            || ir.contains("call i32 @oreslang_source_actor_scalar_vm_execute"),
        "missing actual actor-owned iterative frame lowering",
    )?;
    // Rename only the OS entry. Actor code and constant bytecode are unchanged.
    let ir = ir.replacen(entry, "define i32 @atto_unused_guest_main()", 1);
    let ll = temp.path.join("guest.ll");
    fs::write(&ll, ir).map_err(|e| e.to_string())?;
    let runtime = root.join("src/main/cpp/oreslang/runtime");
    for (name, flags) in [
        ("O0", vec!["-O0"]),
        ("O2", vec!["-O2"]),
        (
            "sanitized",
            vec![
                "-O1",
                "-g",
                "-fno-omit-frame-pointer",
                "-fsanitize=address,undefined",
            ],
        ),
    ] {
        let binary = temp.path.join(name);
        let mut command = Command::new(clang);
        command
            .args(flags)
            .args(["-pthread", "-DORESLANG_SOURCE_ACTOR_TESTING"])
            .arg(format!("-I{}", root.join("src/main/cpp").display()))
            .arg(&ll)
            .arg(root.join("tests/source_actor_compiled_isolation_harness.c"));
        for file in [
            "ActorOwnedI64Heap.c",
            "NativeActorScheduler.c",
            "NativeOresVM.c",
            "NativeActorFuture.c",
            "SourceActorBootstrap.c",
            "NativeExecutionContextStore.c",
            "NativeContinuationStore.c",
            "NativeAwaitTraceBridge.c",
            "NativeLogicalTrace.c",
        ] {
            command.arg(runtime.join(file));
        }
        let linked = command
            .arg("-o")
            .arg(&binary)
            .output()
            .map_err(|e| e.to_string())?;
        require(
            linked.status.success(),
            format!("{name}: {}", stderr(&linked)),
        )?;
        // Low-stack native runs prove the admitted 100000-deep request is
        // stopped by the logical frame quota before a recursive native fault.
        // ASan uses its normal stack to avoid confusing its own instrumentation.
        let mut execution = if name == "sanitized" {
            let mut command = Command::new(&binary);
            command
                .env("ASAN_OPTIONS", "halt_on_error=1")
                .env("UBSAN_OPTIONS", "halt_on_error=1:print_stacktrace=1");
            command
        } else {
            let mut command = Command::new("bash");
            command
                .args(["-c", "ulimit -s 512; exec \"$1\"", "atto-isolation"])
                .arg(&binary);
            command
        };
        let output = execute_bounded(&mut execution, &temp.path.join(name))?;
        require(
            output.status.success(),
            format!("{name}: {:?}\n{}", output.status, stderr(&output)),
        )?;
        require(stdout(&output).trim() == "COMPILED_ACTOR_ISOLATION_PASS actors=3 frame_bytes=65536 sibling=9 replacement=11",
            format!("{name}: missing compiled execution witness"))?;
        let diagnostics = stderr(&output);
        let vm: Vec<_> = diagnostics
            .lines()
            .filter(|line| line.starts_with("SOURCE_ACTOR_SCALAR_VM_VERIFIED "))
            .collect();
        require(
            vm.len() == 3,
            format!("{name}: missing per-actor VM receipts: {diagnostics}"),
        )?;
        let frames: Vec<_> = diagnostics.lines()
            .filter(|line| line.starts_with("SOURCE_ACTOR_FRAME_RETIRE_VERIFIED "))
            .collect();
        require(frames.len() == 3, "missing frame-retirement receipts")?;
        let mut actors = std::collections::BTreeSet::new();
        for (index, (frame, machine)) in frames.iter().zip(&vm).enumerate() {
            let actor = verify_frame_vm(frame, machine, if index == 0 { 1 } else { 0 })?;
            require(actors.insert(actor), "duplicate actor retirement identity")?;
        }
        let stopped: Vec<_> = diagnostics
            .lines()
            .filter(|line| line.starts_with("SOURCE_ACTOR_SPAWN_STOP_VERIFIED "))
            .collect();
        require(stopped.len() == 3,
            format!("{name}: missing physical actor stop receipts"))?;
        let receipts = stopped.iter().map(|line| stop_receipt(line))
            .collect::<Result<Vec<_>, _>>()?;
        // The harness physically stops failed, replacement, then sibling.
        // Main's failure receipt records a failed callback, never a success.
        require(receipts[0] == (1, 0, 0, 1, 0xA7700001) && receipts[1] == (1, 11, 1, 0, 0) &&
            receipts[2] == (2, 9, 2, 0, 0),
            format!("{name}: unexpected terminal delivery receipts: {receipts:?}"))?;
        println!("PASS compiled actor isolation {name}: nonoverlapping native frame arenas, quota fault, sibling and replacement");
    }
    Ok(())
}
