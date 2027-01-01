//! `--emit-debug-nominal-object-v1`: spawns and sends tell the runtime which
//! statement they are, and the map says where it is.
//! In each fixture every spawn and send has a line of its own.
#![cfg(all(unix, target_pointer_width = "64"))]
use std::{
    collections::BTreeSet,
    fs,
    path::{Path, PathBuf},
    process::{Command, Output},
};

const FIXTURES: [&str; 2] = ["places", "slots"];
const SITE_CALL: &[u8] = b"atto_source_mail_site_v1";

struct Dir(PathBuf);
impl Drop for Dir {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}
fn dir(name: &str, source: &str) -> Dir {
    let path = std::env::temp_dir().join(format!("atto-actsite-{name}-{}", std::process::id()));
    fs::create_dir(&path).expect("exclusive test directory");
    let path = path.canonicalize().unwrap();
    fs::write(path.join("p.atto"), source).unwrap();
    Dir(path)
}
fn fixture(name: &str) -> String {
    let base = Path::new(env!("CARGO_MANIFEST_DIR")).join("tests/fixtures/actor-sites");
    fs::read_to_string(base.join(format!("{name}.atto"))).unwrap()
}
fn compiler(dir: &Dir, args: &[&str]) -> Output {
    Command::new(env!("CARGO_BIN_EXE_atto-llvm"))
        .current_dir(&dir.0)
        .args(args)
        .output()
        .unwrap()
}
fn ok(out: Output) -> Vec<u8> {
    let error = String::from_utf8_lossy(&out.stderr);
    assert!(out.status.success(), "{error}");
    out.stdout
}
fn debug(dir: &Dir) -> Output {
    let args = [
        "--emit-debug-nominal-object-v1",
        "p.atto",
        "p.atto",
        "m",
        "-o",
        "debug.o",
    ];
    compiler(dir, &args)
}
/// The line of each row of the map.
fn rows(dir: &Dir) -> Vec<usize> {
    let map = fs::read_to_string(dir.0.join("m")).unwrap();
    let lines = map.split("\"line\":").skip(1);
    lines
        .map(|rest| rest[..rest.find(',').unwrap()].parse().unwrap())
        .collect()
}
/// What the source does on a line, as the runtime names it.
fn kind(line: &str) -> Option<&'static str> {
    // An argument is evaluated before the call that takes it.
    if line.contains("spawn ") || line.contains(".spawn(") {
        Some("spawn")
    } else if line.contains(".send(") || line.contains(".broadcast(") {
        Some("send")
    } else {
        None
    }
}
/// The object that users get without the option.
fn plain(dir: &Dir) -> Vec<u8> {
    ok(compiler(
        dir,
        &["--emit-nominal-llvm-v1", "p.atto", "-o", "plain.ll"],
    ));
    let flags = [
        "-Wno-override-module",
        "-O2",
        "-c",
        "plain.ll",
        "-o",
        "plain.o",
    ];
    ok(Command::new("clang")
        .current_dir(&dir.0)
        .args(flags)
        .output()
        .unwrap());
    fs::read(dir.0.join("plain.o")).unwrap()
}
fn has(object: &[u8], symbol: &[u8]) -> bool {
    object.windows(symbol.len()).any(|part| part == symbol)
}

#[test]
fn the_map_has_exactly_the_statements_that_spawn_or_send() {
    for name in FIXTURES {
        let source = fixture(name);
        let dir = dir(name, &source);
        ok(debug(&dir));
        assert!(
            has(&fs::read(dir.0.join("debug.o")).unwrap(), SITE_CALL),
            "{name}"
        );
        let code = source
            .lines()
            .enumerate()
            .filter(|(_, line)| !line.starts_with("//"));
        let expected: BTreeSet<_> = code
            .filter_map(|(at, line)| kind(line).map(|_| at + 1))
            .collect();
        let rows = rows(&dir);
        assert_eq!(
            rows.iter().copied().collect::<BTreeSet<_>>(),
            expected,
            "{name}"
        );
        assert_eq!(rows.len(), expected.len(), "{name}");
        assert!(!has(&plain(&dir), SITE_CALL), "{name}");
    }
}

#[test]
fn programs_without_actors_are_refused_and_nothing_is_written() {
    let dir = dir("none", "pub fnc main(): int { return 0; }\n");
    let out = debug(&dir);
    assert!(!out.status.success());
    let error = String::from_utf8_lossy(&out.stderr);
    assert!(error.contains("E_DEBUG_UNSUPPORTED"), "{error}");
    assert_eq!(
        fs::read_dir(&dir.0).unwrap().count(),
        1,
        "only the source is left"
    );
}

/// The ordinary program and the one for debugging, linked with `runtime`.
fn link(dir: &Dir, runtime: &Path) {
    let builder =
        Path::new(env!("CARGO_MANIFEST_DIR")).join("../scripts/build-native-source-cli.sh");
    plain(dir);
    ok(debug(dir));
    std::thread::scope(|scope| {
        for (name, events) in [("plain", "0"), ("debug", "1")] {
            let builder = &builder;
            scope.spawn(move || {
                let input = dir.0.join(format!("{name}.o"));
                ok(Command::new("bash")
                    .arg(builder)
                    .args([&input, &dir.0.join(name)])
                    .env("ATTO_RUNTIME_OBJECTS", runtime)
                    .env("ATTO_ACTOR_EVENTS", events)
                    .output()
                    .unwrap());
            });
        }
    });
}

/// Every recorded spawn and send names a line that does just that.
#[test]
fn recorded_events_name_their_line() {
    let shared = dir("runtime", "");
    for name in FIXTURES {
        let source = fixture(name);
        let lines: Vec<_> = source.lines().collect();
        let dir = dir(&format!("run-{name}"), &source);
        link(&dir, &shared.0);
        let rows = rows(&dir);
        let run = |object: &str, args: &[&str]| {
            let program = dir.0.join(object).join("native-cli");
            let out = Command::new(program).args(args).output().unwrap();
            let text = String::from_utf8(out.stdout).unwrap();
            let mut lines: Vec<_> = text.lines().map(String::from).collect();
            lines.sort_unstable(); // actors may interleave
            (out.status.code(), lines)
        };
        for carriers in ["1", "4"] {
            let file = dir.0.join(format!("events-{carriers}"));
            let file = file.to_str().unwrap();
            let args = ["--carriers", carriers, "--actor-events", file, "--"];
            let expected = run("plain", &["--carriers", carriers, "--"]);
            assert_eq!(run("debug", &args), expected, "{name}");
            let events = fs::read_to_string(file).unwrap();
            let mut seen = BTreeSet::new();
            for event in events.lines().filter(|line| line.starts_with("event\t")) {
                let fields: Vec<_> = event.split('\t').collect();
                if let Ok(row) = fields[8].parse::<usize>() {
                    let line = lines[rows[row] - 1];
                    assert_eq!(kind(line), Some(fields[5]), "{name}: {event}");
                    seen.insert(row);
                } else {
                    assert!(!["spawn", "send"].contains(&fields[5]), "{name}: {event}");
                }
            }
            assert_eq!(seen.len(), rows.len(), "{name}: every statement ran");
        }
    }
}

/// A build that is not the one of the map must not pass for it.
#[test]
fn the_map_names_the_object_and_is_never_overwritten() {
    let dir = dir("bind", &fixture("slots"));
    ok(debug(&dir));
    let map = fs::read_to_string(dir.0.join("m")).unwrap();
    let object = dir.0.join("debug.o");
    let sum = ok(Command::new("shasum")
        .args(["-a", "256"])
        .arg(&object)
        .output()
        .unwrap());
    let digest = String::from_utf8(sum).unwrap()[..64].to_owned();
    assert!(
        map.contains(&format!("\"artifact_sha256\":\"{digest}\"")),
        "{map}"
    );
    fs::remove_file(&object).unwrap();
    let again = debug(&dir);
    assert!(!again.status.success() && !object.exists());
    assert_eq!(fs::read_to_string(dir.0.join("m")).unwrap(), map);
}

#[test]
fn the_manifest_claims_the_debugger_and_nothing_else() {
    let dir = dir("caps", "");
    let text = String::from_utf8(ok(compiler(&dir, &["--instrument-capabilities"]))).unwrap();
    assert!(text.contains(r#""debugger": {"modes": ["aot_dormant"], "level": "L1"}"#));
    assert_eq!(text.matches("\"level\": \"L0\"").count(), 4);
    assert!(!compiler(&dir, &["--instrument-capabilities", "x"])
        .status
        .success());
}
