use std::fs;
use std::io::{BufRead, BufReader, Read, Write};
use std::os::fd::OwnedFd;
use std::os::unix::net::UnixStream;
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Output, Stdio};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

const CHANNEL_FUTURES: &str = include_str!("fixtures/native-continuation-channel-futures.atto");
const CHANNEL_JOIN_CYCLE: &str = include_str!("fixtures/native-closed-channel-join-cycle.atto");

const RECEIVE_ORDER: &str = r#"pub suspends fnc main(): int {
    val Channel<int> values = Channel.new<int>(0);
    val TaskFuture<int> child = task<int> {
        val Future<void> firstSend = nb writech values, 4;
        val Future<void> secondSend = nb writech values, 2;
        await secondSend;
        await firstSend;
        return 0;
    };
    val Future<Result<Option<int>,IoError>> firstRead = nb readch values;
    val Future<Result<Option<int>,IoError>> secondRead = nb readch values;
    val secondResult = await secondRead;
    val int second = secondResult.unwrap().unwrap();
    val firstResult = await firstRead;
    val int first = firstResult.unwrap().unwrap();
    val int joined = await child;
    return first * 10 + second + joined;
}
"#;

const COMBINED: &str = r#"pub suspends fnc main(): int {
    val Channel<int> data = Channel.new<int>(0);
    val TaskFuture<int> child = task<int> {
        await std.time.sleep(10ms);
        rt cooperate;
        writech data, 40;
        return 2;
    };
    await readable(0);
    data >> val outcome;
    val int received = outcome.unwrap().unwrap();
    val int joined = await child;
    return received + joined;
}
"#;

const TIMERS: &str = r#"pub susp fnc main(): int {
    await sleep(2_000us);
    sleep_blocking(0ns);
    rt cooperate;
    return 42;
}
"#;

const VOID_ROOT: &str = r#"pub susp fnc main(): void {
    let int count = 0;
    while (count < 2) {
        await sleep(2ms);
        set count <- count + 1;
    }
    return;
}
"#;

const COOPERATIVE_LOOP: &str = r#"pub suspends fnc main(): int {
    val Channel<int> data = Channel.new<int>(0);
    val TaskFuture<int> child = task<int> {
        let int rounds = 0;
        while (rounds < 3) {
            await std.time.sleep(0ns);
            set rounds <- rounds + 1;
        }
        writech data, 40;
        return rounds - 2;
    };
    let int count = 0;
    let int tally = 0;
    while (count < 1700) {
        set count <- count + 1;
        if (count == 1100) {
            val int one = 1;
            rt cooperate;
            set tally <- tally + one;
        } else {
            set tally <- tally + 0;
        } fi
    }
    data >> val message;
    val int received = message.unwrap().unwrap();
    val int joined = await child;
    return received + joined + tally + count - 1700;
}
"#;

const ASYNC_ITERATOR: &str = r#"pub async gen* values(): AsyncIterator<int> {
    val int first = 19;
    yield first;
    await std.time.sleep(1ms);
    yield first + 4;
    await std.time.sleep(10s);
    yield -100;
    return;
}
pub suspends fnc main(): int {
    val AsyncIterator<int> stream = values();
    val IteratorResult<int> first = await stream.next();
    await readable(0);
    val IteratorResult<int> second = await stream.next();
    await stream.close();
    val IteratorResult<int> terminal = await stream.next();
    val IteratorResult<int> repeated = await stream.next();
    let int result = 0;
    if (terminal.done && repeated.done) {
        set result <- first.value.unwrap() + second.value.unwrap();
    } fi
    return result;
}
"#;

const ITERATOR_EXHAUSTION: &str = r#"async gen* values(): AsyncIterator<int> {
    let int index = 0;
    while (index < 2) {
        yield -9223372036854775808 + index;
        set index <- index + 1;
    }
    return;
}
pub suspends fnc main(): int {
    val AsyncIterator<int> stream = values();
    val IteratorResult<int> first = await stream.next();
    val IteratorResult<int> second = await stream.next();
    val IteratorResult<int> terminal = await stream.next();
    await stream.close();
    await stream.close();
    let int result = 0;
    if (!first.done && !second.done && terminal.done) {
        set result <- second.value.unwrap() - first.value.unwrap() + 41;
    } fi
    return result;
}
"#;

const CRITICAL_FAST: &str = r#"pub suspends fnc main(): int {
    val gate = SharedMutex.new(0);
    let int result = 17;
    critical gate {
        set result <- result + 2;
    }
    critical gate {
        if (result == 19) {
            return result + 23;
        } fi
    }
    return 0;
}
"#;

const SCALAR_CHILD: &str = include_str!("fixtures/native-scalar-child-critical.atto");
const TIMED_CHILD: &str = r#"pub suspends fnc main(): int {
    val TaskFuture<int> child = task<int> {
        val int value = 42;
        rt cooperate;
        await std.time.sleep(1ms);
        return value;
    };
    return await child;
}
"#;

const CRITICAL_CONTENDED: &str = r#"pub suspends fnc main(): int {
    val gate = SharedMutex.new(0);
    val Channel<int> data = Channel.new<int>(0);
    val TaskFuture<int> child = task<int> {
        let int first = 17;
        critical gate {
            set first <- first + 1;
        }
        writech data, first;
        return 2;
    };
    await readable(0);
    let int second = 19;
    critical gate {
        set second <- second + 3;
    }
    data >> val message;
    val int received = message.unwrap().unwrap();
    val int joined = await child;
    return received + second + joined;
}
"#;

struct Scratch(PathBuf);

impl Scratch {
    fn new() -> Self {
        let time = SystemTime::now().duration_since(UNIX_EPOCH).unwrap();
        let path = std::env::temp_dir().join(format!(
            "atto-continuation-{}-{}",
            std::process::id(),
            time.as_nanos()
        ));
        fs::create_dir(&path).unwrap();
        Self(path)
    }
}

impl Drop for Scratch {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

struct Harness {
    compiler: PathBuf,
    clang: PathBuf,
    auditor: PathBuf,
    driver: PathBuf,
}

impl Harness {
    fn compile(&self, work: &Path, text: &str, opt: &str) -> PathBuf {
        let source = work.join("guest.atto");
        let guest = work.join("guest");
        fs::write(&source, text).unwrap();
        let status = Command::new("bash")
            .arg(&self.driver)
            .arg(source)
            .arg(&guest)
            .env("ORESLANG_LLVMC", &self.compiler)
            .env("CLANG", &self.clang)
            .env("ORES_NO_GC_IR_AUDIT", &self.auditor)
            .env("ORESLANG_LLVM_AOT_OPT_LEVEL", opt)
            .status()
            .unwrap();
        assert!(status.success(), "compilation failed at O{opt}");
        guest
    }

    fn reject(&self, work: &Path, text: &str) {
        let source = work.join("invalid.atto");
        fs::write(&source, text).unwrap();
        let output = Command::new(&self.compiler)
            .arg("--target=host")
            .arg(source)
            .output()
            .unwrap();
        assert!(
            !output.status.success() && output.stdout.is_empty(),
            "{text}"
        );
    }

    fn compile_critical_control(&self, work: &Path, text: &str, opt: &str) -> PathBuf {
        let root = self.driver.parent().unwrap().parent().unwrap();
        let cpp = root.join("src/main/cpp");
        let runtime = cpp.join("oreslang/runtime");
        let source = work.join("critical.atto");
        let ir = work.join("critical.ll");
        let guest = work.join("critical");
        fs::write(&source, text).unwrap();
        let lowered = Command::new(&self.compiler)
            .args(["--target=host"])
            .arg(source)
            .output()
            .unwrap();
        assert!(lowered.status.success(), "{lowered:?}");
        fs::write(&ir, lowered.stdout).unwrap();
        assert!(Command::new(&self.auditor)
            .arg(&ir)
            .status()
            .unwrap()
            .success());
        let level = format!("-O{opt}");
        let mut objects = Vec::new();
        for (file, name, rename) in [
            (
                runtime.join("NativeActorScheduler.c"),
                "scheduler.o",
                "-Dores_native_actor_scheduler_open_with_options=atto_test_real_scheduler_open",
            ),
            (
                runtime.join("SourceContinuation.c"),
                "continuation.o",
                "-Doreslang_source_continuation_arm=atto_test_real_continuation_arm",
            ),
        ] {
            let object = work.join(name);
            assert!(Command::new(&self.clang)
                .args([&level, "-c", "-std=c11", "-pthread", rename, "-I"])
                .arg(&cpp)
                .arg(file)
                .arg("-o")
                .arg(&object)
                .status()
                .unwrap()
                .success());
            objects.push(object);
        }
        assert!(Command::new(&self.clang)
            .args([&level, "-pthread", "-I"])
            .arg(cpp)
            .args(objects)
            .arg(root.join("tests/source_critical_control_driver.c"))
            .arg(ir)
            .arg("-o")
            .arg(&guest)
            .status()
            .unwrap()
            .success());
        guest
    }
}

fn collect(mut child: Child) -> Output {
    let deadline = Instant::now() + Duration::from_secs(8);
    while child.try_wait().unwrap().is_none() {
        if Instant::now() >= deadline {
            let _ = child.kill();
            let _ = child.wait();
            panic!("compiled guest did not retire");
        }
        thread::sleep(Duration::from_millis(2));
    }
    child.wait_with_output().unwrap()
}

fn take_stealing_report(report: &mut String, limit: usize) -> (usize, u64) {
    let prefix = format!("scheduler_mode=work-stealing carrier_limit={limit} spawned_carriers=");
    let (guest_report, policy_report) = report.split_once(&prefix).expect(report);
    let (spawned, stolen) = policy_report.trim_end().split_once(" stolen_turns=").expect(report);
    let result = (spawned.parse().expect(report), stolen.parse().expect(report));
    report.truncate(guest_report.len());
    result
}

fn socket_wait(guest: &Path, modes: &[&str], iterator: bool) {
    let caller = modes.contains(&"--single-threaded");
    let (mut peer, inherited) = UnixStream::pair().unwrap();
    let (diagnostics, report) = UnixStream::pair().unwrap();
    diagnostics
        .set_read_timeout(Some(Duration::from_secs(8)))
        .unwrap();
    let mut child = Command::new(guest)
        .args(modes)
        .arg("--report-waits")
        .stdin(Stdio::from(OwnedFd::from(inherited)))
        .stdout(Stdio::piped())
        .stderr(Stdio::from(OwnedFd::from(report)))
        .spawn()
        .unwrap();

    // Withhold every byte until the producer has reached its independent
    // suspension with the root's socket watch pending.
    let mut reader = BufReader::new(diagnostics);
    let mut progress = String::new();
    let expected_progress = if iterator {
        "io_armed iterator_waiting_for_pull\n"
    } else {
        "io_armed child_resumed\n"
    };
    if reader.read_line(&mut progress).is_err() || progress != expected_progress {
        let _ = child.kill();
        let _ = child.wait();
        panic!("no independent child progress while the socket was idle: {progress:?}");
    }
    assert_eq!(
        child.try_wait().unwrap(),
        None,
        "root left before socket readiness"
    );
    #[cfg(target_os = "linux")]
    if caller {
        let threads = fs::read_dir(format!("/proc/{}/task", child.id()))
            .unwrap()
            .count();
        if threads != 1 {
            let _ = child.kill();
            let _ = child.wait();
            panic!("caller-driven guest had {threads} OS threads while parked");
        }
    }
    if let Err(error) = peer.write_all(b"x") {
        let _ = child.kill();
        let _ = child.wait();
        panic!("failed to signal the inherited socket: {error}");
    }
    let output = collect(child);
    let mut final_report = String::new();
    reader.read_to_string(&mut final_report).unwrap();
    assert_eq!(output.status.code(), Some(42), "{output:?} {final_report}");
    assert!(output.stdout.is_empty(), "{output:?}");
    let mut expected = if iterator {
        String::from("timer_wakes=1 io_wakes=1 cooperations=0\n")
    } else {
        String::from("timer_wakes=1 io_wakes=1 cooperations=1\nchannel_fast=1 channel_wakes=1\n")
    };
    if caller {
        expected.push_str("caller_carrier=1 spawned_carriers=0\n");
    }
    if modes.contains(&"--scheduler-mode=3") {
        let (spawned, stolen) = take_stealing_report(&mut final_report, if caller { 1 } else { 2 });
        if caller {
            assert_eq!((spawned, stolen), (0, 0));
        } else {
            assert!((1..=2).contains(&spawned));
        }
    }
    assert_eq!(final_report, expected);
}

fn critical_socket_wait(guest: &Path, scalar_child: bool, modes: &[&str]) {
    let (mut peer, inherited) = UnixStream::pair().unwrap();
    let (diagnostics, report) = UnixStream::pair().unwrap();
    diagnostics
        .set_read_timeout(Some(Duration::from_secs(8)))
        .unwrap();
    let mut child = Command::new(guest)
        .args(modes)
        .arg("--report-waits")
        .stdin(Stdio::from(OwnedFd::from(inherited)))
        .stdout(Stdio::piped())
        .stderr(Stdio::from(OwnedFd::from(report)))
        .spawn()
        .unwrap();
    let mut reader = BufReader::new(diagnostics);
    let mut first = String::new();
    if reader.read_line(&mut first).is_err()
        || first != "holder-entered\n"
        || peer.write_all(b"x").is_err()
    {
        let _ = child.kill();
        let _ = child.wait();
        panic!("compiled holder failed to enter before the socket fired: {first:?}");
    }
    let output = collect(child);
    let mut diagnostics = String::new();
    reader.read_to_string(&mut diagnostics).unwrap();
    assert_eq!(output.status.code(), Some(42), "{output:?} {diagnostics}");
    assert!(output.stdout.is_empty(), "{output:?}");
    if !modes.is_empty() {
        let (spawned, _) = take_stealing_report(&mut diagnostics, 2);
        assert_eq!(spawned, 2);
    }
    if scalar_child {
        assert!(diagnostics.starts_with(
            "observer-ran-while-guard-held\ntimer_wakes=1 io_wakes=1 cooperations=0\ncritical_fast=1 critical_wakes=1\n"), "{diagnostics}");
        assert!(diagnostics.ends_with("join_fast=1 join_wakes=0\n")
            || diagnostics.ends_with("join_fast=0 join_wakes=1\n"), "{diagnostics}");
    } else {
        assert_eq!(diagnostics,
            "observer-ran-while-guard-held\ntimer_wakes=0 io_wakes=1 cooperations=0\ncritical_fast=1 critical_wakes=1\nchannel_fast=1 channel_wakes=1\n");
    }
}

fn closed_join(harness: &Harness, work: &Path) {
    for opt in ["0", "2"] {
        for (source, expected) in [
            (CHANNEL_JOIN_CYCLE.to_owned(), "child -channel-> root -join-> child"),
            (CHANNEL_JOIN_CYCLE.replace("    val int joined", "    await sleep(10ms);\n    val int joined"),
                "root -join-> child -channel-> root"),
        ] {
            let guest = harness.compile(work, &source, opt);
            let output = collect(Command::new(&guest).arg("--single-threaded")
                .stdout(Stdio::piped()).stderr(Stdio::piped()).spawn().unwrap());
            assert_eq!(output.status.code(), Some(125), "{output:?}");
            assert_eq!(output.stderr, format!("DeadlockDetectedError: {expected}\n").as_bytes());
            assert!(output.stdout.is_empty());
            let parallel = collect(Command::new(guest).args(["--carriers=2", "--scheduler-mode=3"])
                .stdout(Stdio::piped()).stderr(Stdio::piped()).spawn().unwrap());
            assert_eq!(parallel.status.code(), Some(125), "{parallel:?}");
            assert!(matches!(parallel.stderr.as_slice(),
                b"DeadlockDetectedError: root -join-> child -channel-> root\n" |
                b"DeadlockDetectedError: child -channel-> root -join-> child\n"), "{parallel:?}");
            assert!(parallel.stdout.is_empty());
        }
        let control = CHANNEL_JOIN_CYCLE.replace(
            "    val int joined = await child;\n    val Future<void> sent = nb writech data, 42;\n    await sent;",
            "    val Future<void> sent = nb writech data, 42;\n    await sent;\n    val int joined = await child;",
        );
        let guest = harness.compile(work, &control, opt);
        let output = collect(Command::new(guest).arg("--single-threaded")
            .stdout(Stdio::piped()).stderr(Stdio::piped()).spawn().unwrap());
        assert_eq!(output.status.code(), Some(42), "{output:?}");
        assert!(output.stdout.is_empty() && output.stderr.is_empty(), "{output:?}");

        // An already-submitted rendezvous send can unblock the child even
        // while the parent has joined it. Queued operations are tested
        // before recording a dependency on a future action by the peer.
        let preissued = control.replace("    await sent;\n    val int joined = await child;",
            "    val int joined = await child;\n    await sent;");
        let guest = harness.compile(work, &preissued, opt);
        let output = collect(Command::new(guest).arg("--single-threaded")
            .stdout(Stdio::piped()).stderr(Stdio::piped()).spawn().unwrap());
        assert_eq!(output.status.code(), Some(42), "{output:?}");
        assert!(output.stdout.is_empty() && output.stderr.is_empty(), "{output:?}");

    }
}

fn main() {
    let mut args: Vec<PathBuf> = std::env::args_os().skip(1).map(PathBuf::from).collect();
    let closed_join_only = args.last().is_some_and(|arg| arg == Path::new("--closed-join"));
    if closed_join_only { args.pop(); }
    let [compiler, clang, auditor, driver]: [PathBuf; 4] = args.try_into().unwrap();
    let harness = Harness {
        compiler,
        clang,
        auditor,
        driver,
    };
    let work = Scratch::new();
    if closed_join_only {
        closed_join(&harness, &work.0);
        return;
    }
    // Long compiler-emitted ROOT loop, no source-level explicit cooperate.
    // The child must run while the root is executing on one caller carrier.
    let automatic = COOPERATIVE_LOOP.replace("1700", "32768").replace("rt cooperate;", "");
    assert!(!automatic.contains("rt cooperate"));
    for opt in ["0", "2"] {
        let guest = harness.compile(&work.0, &automatic, opt);
        for quantum in [128u32, 512, 2048] {
            let flag = format!("--scheduler-quantum={quantum}");
            for modes in [&["--single-threaded"][..], &["--carriers=2", "--scheduler-mode=3"]] {
                let output = collect(Command::new(&guest).args(modes)
                    .args(["--report-waits", flag.as_str()])
                    .stdout(Stdio::piped()).stderr(Stdio::piped()).spawn().unwrap());
                assert_eq!(output.status.code(), Some(42), "{opt} {quantum} {modes:?} {output:?}");
                assert!(output.stdout.is_empty());
                let report = String::from_utf8(output.stderr).unwrap();
                let line = report.lines().find(|s| s.starts_with("timer_wakes=3 io_wakes=0 cooperations=")).expect(&report);
                let actual: u32 = line.rsplit('=').next().unwrap().parse().unwrap();
                // Time-triggered polls may increase this count; no exact wall-clock claim.
                assert!(actual >= (32768 - 1) / quantum, "{opt} {quantum} {modes:?} {report}");
                if modes == ["--single-threaded"] {
                    assert!(report.contains("sibling_started_during_cooperation=1"), "{report}");
                    assert!(report.contains("caller_carrier=1 spawned_carriers=0"), "{report}");
                }
                println!("AUTOMATIC_ROOT_LOOP_PASS opt={opt} quantum={quantum} modes={modes:?} cooperations={actual}");
            }
        }
    }
    for opt in ["0", "2"] {
        for (source, cooperations) in [(SCALAR_CHILD, 0), (TIMED_CHILD, 1)] {
            let guest = harness.compile(&work.0, source, opt);
            for modes in [&["--single-threaded"][..], &["--carriers=1"], &[], &["--scheduler=round-robin"],
                &["--carriers=2", "--scheduler-mode=3"]] {
                let output = collect(Command::new(&guest)
                    .args(modes).arg("--report-waits")
                    .stdout(Stdio::piped()).stderr(Stdio::piped()).spawn().unwrap());
                assert_eq!(output.status.code(), Some(42), "{modes:?} {output:?}");
                let diagnostics = std::str::from_utf8(&output.stderr).unwrap();
                assert!(diagnostics.contains(&format!("timer_wakes=1 io_wakes=0 cooperations={cooperations}\n"))
                    && (diagnostics.contains("join_fast=1 join_wakes=0\n")
                        || diagnostics.contains("join_fast=0 join_wakes=1\n")), "{diagnostics}");
                if modes == ["--single-threaded"] && cooperations == 1 {
                    assert!(diagnostics.contains("join_fast=0 join_wakes=1\n"), "{diagnostics}");
                }
                assert!(output.stdout.is_empty(), "{output:?}");
            }
        }
        let guest = harness.compile(&work.0, CRITICAL_FAST, opt);
        let output = collect(
            Command::new(guest)
                .args(["--single-threaded", "--report-waits"])
                .stdout(Stdio::piped())
                .stderr(Stdio::piped())
                .spawn()
                .unwrap(),
        );
        assert_eq!(output.status.code(), Some(42), "{output:?}");
        assert_eq!(output.stderr,
            b"timer_wakes=0 io_wakes=0 cooperations=0\ncritical_fast=2 critical_wakes=0\ncaller_carrier=1 spawned_carriers=0\n");
        let guest = harness.compile_critical_control(&work.0, CRITICAL_CONTENDED, opt);
        critical_socket_wait(&guest, false, &[]);
        critical_socket_wait(&guest, false, &["--carriers=2", "--scheduler-mode=3"]);
        let controlled_scalar_child = SCALAR_CHILD.replace("  let int sum", "  await readable(0);\n  let int sum");
        let guest = harness.compile_critical_control(&work.0, &controlled_scalar_child, opt);
        critical_socket_wait(&guest, true, &[]);
        critical_socket_wait(&guest, true, &["--carriers=2", "--scheduler-mode=3"]);
        let guest = harness.compile(&work.0, COMBINED, opt);
        for modes in [&["--single-threaded"][..], &["--carriers=1"], &["--scheduler=round-robin"],
            &["--carriers=2", "--scheduler-mode=3"], &["--single-threaded", "--scheduler-mode=3"]] {
            socket_wait(&guest, modes, false);
        }
        for (source, count) in [(CHANNEL_FUTURES, 2), (RECEIVE_ORDER, 4)] {
            let guest = harness.compile(&work.0, source, opt);
            let report = format!("channel_submissions={count} channel_completions={count}");
            for modes in [&["--single-threaded"][..], &["--carriers=1"], &[], &["--scheduler=round-robin"],
                &["--carriers=2", "--scheduler-mode=3"]] {
                let output = collect(Command::new(&guest)
                    .args(modes).arg("--report-waits")
                    .stdout(Stdio::piped()).stderr(Stdio::piped()).spawn().unwrap());
                assert_eq!(output.status.code(), Some(42), "{modes:?} {output:?}");
                assert!(output.stdout.is_empty(), "{output:?}");
                let diagnostics = String::from_utf8(output.stderr).unwrap();
                assert!(diagnostics.lines().any(|line| line == report), "{diagnostics}");
                if modes == ["--single-threaded"] {
                    assert!(diagnostics.contains("caller_carrier=1 spawned_carriers=0"));
                }
            }
        }
        let guest = harness.compile(&work.0, ASYNC_ITERATOR, opt);
        for modes in [&["--single-threaded"][..], &["--carriers=1"], &["--scheduler=round-robin"],
            &["--carriers=2", "--scheduler-mode=3"], &["--single-threaded", "--scheduler-mode=3"]] {
            socket_wait(&guest, modes, true);
        }
        let guest = harness.compile(&work.0, ITERATOR_EXHAUSTION, opt);
        let output = collect(
            Command::new(guest)
                .arg("--single-threaded")
                .spawn()
                .unwrap(),
        );
        assert_eq!(output.status.code(), Some(42), "{output:?}");
        let guest = harness.compile(&work.0, TIMERS, opt);
        let output = collect(
            Command::new(guest)
                .args(["--single-threaded", "--report-waits"])
                .stdout(Stdio::piped())
                .stderr(Stdio::piped())
                .spawn()
                .unwrap(),
        );
        assert_eq!(output.status.code(), Some(42), "{output:?}");
        assert!(output.stdout.is_empty(), "{output:?}");
        assert_eq!(
            output.stderr,
            b"timer_wakes=2 io_wakes=0 cooperations=1\ncaller_carrier=1 spawned_carriers=0\n"
        );
        let guest = harness.compile(&work.0, VOID_ROOT, opt);
        for mode in ["--single-threaded", "--carriers=4"] {
            let output = collect(Command::new(&guest).args([mode, "--report-waits"])
                .stdout(Stdio::piped()).stderr(Stdio::piped()).spawn().unwrap());
            assert_eq!(output.status.code(), Some(0), "{output:?}");
            assert!(output.stdout.is_empty(), "{output:?}");
            let waits = String::from_utf8(output.stderr).unwrap();
            assert!(waits.starts_with("timer_wakes=2 io_wakes=0 cooperations=0\n"), "{waits}");
        }
        harness.reject(&work.0, &VOID_ROOT.replace("return;", "return 42;"));
        harness.reject(&work.0, &VOID_ROOT.replace("set count <-", "set unknown <-"));
        let no_loop = harness.compile(&work.0, TIMERS, opt);
        let description = collect(Command::new(&no_loop).arg("--describe-scheduler")
            .stdout(Stdio::piped()).stderr(Stdio::piped()).spawn().unwrap());
        assert_eq!(description.status.code(), Some(0));
        assert!(String::from_utf8(description.stdout).unwrap().contains("\"supported\":false"));
        let unsupported = collect(Command::new(&no_loop).arg("--scheduler-quantum=512")
            .stdout(Stdio::piped()).stderr(Stdio::piped()).spawn().unwrap());
        assert_eq!(unsupported.status.code(), Some(64));
        assert!(unsupported.stdout.is_empty());
        let guest = harness.compile(&work.0, COOPERATIVE_LOOP, opt);
        let description = collect(Command::new(&guest).arg("--describe-scheduler")
            .stdout(Stdio::piped()).stderr(Stdio::piped()).spawn().unwrap());
        assert_eq!(description.status.code(), Some(0));
        assert!(description.stderr.is_empty());
        assert_eq!(String::from_utf8(description.stdout).unwrap(),
            "{\"schema\":\"atto.scheduler.capabilities.v1\",\"profile\":\"llvm-scalar-continuation\",\"modes\":[0,2,3],\"threads\":{\"min\":1,\"max\":10},\"quantum\":{\"supported\":true,\"min\":128,\"max\":65536,\"default\":512},\"clock_modes\":[],\"caller_driven\":true}\n");
        #[cfg(target_os = "linux")]
        {
            // /dev/full makes the required report fail without a signal.
            // A valid guest returns 42; failed report admission returns 125.
            let full = std::fs::OpenOptions::new().write(true).open("/dev/full").unwrap();
            let probe = collect(Command::new(&guest).arg("--describe-scheduler")
                .stdout(Stdio::from(full)).stderr(Stdio::piped()).spawn().unwrap());
            assert_eq!(probe.status.code(), Some(125));
            let full = std::fs::OpenOptions::new().write(true).open("/dev/full").unwrap();
            let launch = collect(Command::new(&guest)
                .args(["--single-threaded", "--report-scheduler"])
                .stdout(Stdio::piped()).stderr(Stdio::from(full)).spawn().unwrap());
            assert_eq!(launch.status.code(), Some(125));
        }
        // Same AOT executable, only runtime settings change. There are 1099
        // committed root backedges before explicit cooperation at count 1100,
        // then 601 after it. The child has only three timer-delimited edges.
        for (quantum, expected) in [(128u32, 13u32), (512, 4), (65536, 1)] {
            let flag = format!("--scheduler-quantum={quantum}");
            let output = collect(Command::new(&guest)
                .args(["--single-threaded", "--scheduler-threads=1", "--scheduler-mode=3",
                    "--report-waits", "--report-scheduler", flag.as_str()])
                .stdout(Stdio::piped()).stderr(Stdio::piped()).spawn().unwrap());
            assert_eq!(output.status.code(), Some(42), "{quantum} {output:?}");
            assert!(output.stdout.is_empty());
            let report = String::from_utf8(output.stderr).unwrap();
            assert!(report.contains(&format!(
                "timer_wakes=3 io_wakes=0 cooperations={expected}\n")), "{report}");
            assert!(report.contains("caller_carrier=1 spawned_carriers=0"), "{report}");
            let expected_config = format!("{{\"schema\":\"atto.scheduler.effective.v1\",\"mode\":3,\"thread_limit\":1,\"quantum\":{quantum},\"quantum_active\":true,\"caller_driven\":true}}");
            assert_eq!(report.lines().next(), Some(expected_config.as_str()));
        }
        for flags in [
            &["--scheduler-quantum=127"][..], &["--scheduler-quantum=65537"],
            &["--scheduler-quantum=4294967296"], &["--scheduler-quantum="],
            &["--scheduler-quantum=+512"], &["--scheduler-quantum=0512"],
            &["--scheduler-quantum=512", "--scheduler-quantum=512"],
            &["--scheduler-threads=1", "--carriers=1"],
            &["--scheduler-threads=11"], &["--single-threaded", "--scheduler-threads=2"],
            &["--describe-scheduler", "--scheduler-quantum=512"],
            &["--report-scheduler", "--report-scheduler"],
        ] {
            let output = collect(Command::new(&guest).args(flags)
                .stdout(Stdio::piped()).stderr(Stdio::piped()).spawn().unwrap());
            assert_eq!(output.status.code(), Some(64), "{flags:?} {output:?}");
            assert!(output.stdout.is_empty());
            assert!(String::from_utf8_lossy(&output.stderr).contains("expected --single-threaded"));
        }
        for mode in [
            "--single-threaded",
            "--carriers=1",
            "--scheduler=round-robin",
        ] {
            let output = collect(
                Command::new(&guest)
                    .args([mode, "--report-waits"])
                    .stdout(Stdio::piped())
                    .stderr(Stdio::piped())
                    .spawn()
                    .unwrap(),
            );
            assert_eq!(output.status.code(), Some(42), "{output:?}");
            assert!(output.stdout.is_empty(), "{output:?}");
            let expected = if mode == "--single-threaded" {
                "timer_wakes=3 io_wakes=0 cooperations=4\nsibling_started_during_cooperation=1\nchannel_fast=1 channel_wakes=1\ncaller_carrier=1 spawned_carriers=0\n"
            } else {
                "timer_wakes=3 io_wakes=0 cooperations=4\nchannel_fast=1 channel_wakes=1\n"
            };
            assert_eq!(output.stderr, expected.as_bytes(), "{mode} {output:?}");
        }
    }
    for wrong in [
        "-1ms",
        "1 ms",
        "1__0ms",
        "1e3ms",
        "1m",
        "18446744073709551616ns",
        "18446744073710ms",
    ] {
        harness.reject(&work.0, &TIMERS.replace("2_000us", wrong));
    }
    for (before, after) in [
        ("await pending_write;", ""),
        ("await pending_write;", "await pending_write; await pending_write;"),
        ("await pending_read", "await pending_write"),
        ("nb readch values", "nb readch wrong"),
        ("Future<Result<Option<int>,IoError>>", "Future<int>"),
        ("read_outcome.unwrap().unwrap()", "read_outcome"),
    ] {
        harness.reject(&work.0, &CHANNEL_FUTURES.replace(before, after));
    }
    // The failed write has a queued receipt to revoke and another frame
    // to retire. A stale completion must never enter the failed guest.
    let failed_channel = CHANNEL_FUTURES.replace("values << 1;",
        "values << (9223372036854775807 + 1);");
    let guest = harness.compile(&work.0, &failed_channel, "2");
    for modes in [&["--single-threaded"][..], &[]] {
        let output = collect(Command::new(&guest).args(modes)
            .stdout(Stdio::piped()).stderr(Stdio::piped()).spawn().unwrap());
        assert_eq!(output.status.code(), Some(125), "{modes:?} {output:?}");
        assert!(output.stdout.is_empty(), "{output:?}");
    }
    harness.reject(&work.0, &TIMERS.replace("pub susp ", "pub "));
    harness.reject(&work.0, &COMBINED.replace("readable(0)", "readable(1)"));
    harness.reject(
        &work.0,
        &COMBINED.replace("await std.time.sleep(10ms)", "await readable(0)"),
    );
    harness.reject(
        &work.0,
        &TIMERS.replace("rt cooperate;", "critical { rt cooperate; }"),
    );
    for (needle, unsafe_source) in [
        ("while (count < 1700)", "while (count)"),
        ("val int one = 1;", "val int one = &count;"),
        ("tally + count - 1700", "tally + one - 1700"),
        ("let int count = 0;", "val int count = 0;"),
    ] {
        harness.reject(&work.0, &COOPERATIVE_LOOP.replace(needle, unsafe_source));
    }
    harness.reject(
        &work.0,
        "pub fnc oreslang_source_continuation_arm(): int { return 0; }\n\
         pub fnc main(): int { return 0; }\n",
    );
    for (needle, replacement) in [
        (
            "values(): AsyncIterator<int>",
            "values(int capture): AsyncIterator<int>",
        ),
        ("yield first;", "yield &first;"),
        ("await stream.next()", "await foreign.next()"),
        ("first.value.unwrap()", "first.value"),
    ] {
        harness.reject(&work.0, &ASYNC_ITERATOR.replace(needle, replacement));
    }
    let empty = ITERATOR_EXHAUSTION.replace("index < 2", "index < 0");
    let unwrapped = empty.replace("return result;", "return first.value.unwrap();");
    let guest = harness.compile(&work.0, &unwrapped, "2");
    let output = collect(Command::new(guest).spawn().unwrap());
    assert_eq!(
        output.status.code(),
        Some(125),
        "empty result unwrap: {output:?}"
    );

    let implicit = ASYNC_ITERATOR
        .replace(
            "    await readable(0);\n    val IteratorResult<int> second",
            "    val IteratorResult<int> second",
        )
        .split("    await stream.close();")
        .next()
        .unwrap()
        .to_owned()
        + "    return first.value.unwrap() + second.value.unwrap();\n}\n";
    let guest = harness.compile(&work.0, &implicit, "2");
    let output = collect(Command::new(guest).spawn().unwrap());
    assert_eq!(
        output.status.code(),
        Some(42),
        "implicit iterator close: {output:?}"
    );
    for invalid in [
        "await sleep(0ns);",
        "rt cooperate;",
        "critical gate { }",
        "while (true) { set result <- 1; }",
        "set result <- &result;",
    ] {
        harness.reject(
            &work.0,
            &CRITICAL_FAST.replace("set result <- result + 2;", invalid),
        );
    }
    for (needle, invalid) in [
        ("await child;", "await sum;"),
        ("return sum + joined + 3;", "val int duplicate = await child; return duplicate;"),
        ("set sum <- sum + 2;", "return sum;"),
        ("set item <- item + 2;", "set item <- item + sum;"),
    ] {
        harness.reject(&work.0, &SCALAR_CHILD.replace(needle, invalid));
    }
    let child_overflow = SCALAR_CHILD.replace("item + 2", "9223372036854775807 + item");
    let guest = harness.compile(&work.0, &child_overflow, "2");
    for mode in ["--single-threaded", "--scheduler=round-robin"] {
        let output = collect(Command::new(&guest).args([mode, "--report-waits"])
            .stderr(Stdio::piped()).spawn().unwrap());
        assert_eq!(output.status.code(), Some(125), "{output:?}");
        assert!(String::from_utf8(output.stderr).unwrap().contains("join_fast=0 join_wakes=0\n"));
    }
    let early_channel_exit = CRITICAL_CONTENDED
        .replace("    await readable(0);\n", "")
        .replace("set second <- second + 3;", "return 42;");
    let guest = harness.compile(&work.0, &early_channel_exit, "2");
    for mode in ["--single-threaded", "--scheduler=round-robin"] {
        let output = collect(Command::new(&guest).arg(mode).spawn().unwrap());
        assert_eq!(output.status.code(), Some(42), "{output:?}");
    }
    let overflow =
        CRITICAL_FAST.replace("set result <- result + 2;", "set result <- 9223372036854775807 + 1;");
    let guest = harness.compile(&work.0, &overflow, "2");
    let output = collect(
        Command::new(guest)
            .arg("--single-threaded")
            .spawn()
            .unwrap(),
    );
    assert_eq!(
        output.status.code(),
        Some(125),
        "checked guard failure: {output:?}"
    );
}
