use std::fs;
use std::io::{BufRead, BufReader, Read, Write};
use std::os::fd::OwnedFd;
use std::os::unix::net::UnixStream;
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Output, Stdio};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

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

const COOPERATIVE_LOOP: &str = r#"pub suspends fnc main(): int {
    val Channel<int> data = Channel.new<int>(0);
    val TaskFuture<int> child = task<int> {
        let int rounds = 0;
        while (rounds < 3) {
            await std.time.sleep(0ns);
            rounds = rounds + 1;
        }
        writech data, 40;
        return rounds - 2;
    };
    let int count = 0;
    let int tally = 0;
    while (count < 1700) {
        count = count + 1;
        if (count == 1100) {
            val int one = 1;
            rt cooperate;
            tally = tally + one;
        } else {
            tally = tally + 0;
        } fi
    }
    data >> val message;
    val int received = message.unwrap().unwrap();
    val int joined = await child;
    return received + joined + tally + count - 1700;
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

fn socket_wait(guest: &Path, option: &str) {
    let (mut peer, inherited) = UnixStream::pair().unwrap();
    let (diagnostics, report) = UnixStream::pair().unwrap();
    diagnostics
        .set_read_timeout(Some(Duration::from_secs(8)))
        .unwrap();
    let mut child = Command::new(guest)
        .args([option, "--report-waits"])
        .stdin(Stdio::from(OwnedFd::from(inherited)))
        .stdout(Stdio::piped())
        .stderr(Stdio::from(OwnedFd::from(report)))
        .spawn()
        .unwrap();

    // Withhold every byte until a scheduler-owned child has passed both its
    // timer wake and its cooperative turn while the root owns a pending watch.
    let mut reader = BufReader::new(diagnostics);
    let mut progress = String::new();
    if reader.read_line(&mut progress).is_err() || progress != "io_armed child_resumed\n" {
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
    if option == "--single-threaded" {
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
    let expected = if option == "--single-threaded" {
        "timer_wakes=1 io_wakes=1 cooperations=1\ncaller_carrier=1 spawned_carriers=0\n"
    } else {
        "timer_wakes=1 io_wakes=1 cooperations=1\n"
    };
    assert_eq!(final_report, expected);
}

fn main() {
    let args: Vec<PathBuf> = std::env::args_os().skip(1).map(PathBuf::from).collect();
    let [compiler, clang, auditor, driver]: [PathBuf; 4] = args.try_into().unwrap();
    let harness = Harness {
        compiler,
        clang,
        auditor,
        driver,
    };
    let work = Scratch::new();
    for opt in ["0", "2"] {
        let guest = harness.compile(&work.0, COMBINED, opt);
        socket_wait(&guest, "--single-threaded");
        socket_wait(&guest, "--carriers=1");
        socket_wait(&guest, "--scheduler=round-robin");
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
        let guest = harness.compile(&work.0, COOPERATIVE_LOOP, opt);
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
                "timer_wakes=3 io_wakes=0 cooperations=4\nsibling_started_during_cooperation=1\ncaller_carrier=1 spawned_carriers=0\n"
            } else {
                "timer_wakes=3 io_wakes=0 cooperations=4\n"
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
}
