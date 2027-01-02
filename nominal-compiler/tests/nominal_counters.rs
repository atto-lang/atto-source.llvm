//! `--emit-coverage-nominal-object-v1` and `--emit-profile-nominal-object-v1`:
//! counters in the object count each statement or call and change nothing else.
//! `fixtures/nominal-counters/*.expected` was written from the map and counters
//! that atto-source.rs gives the same source, and atto-source.cranelift is tested
//! with the same files: the result of a program without actors, then
//! `key kind line:column hits` for each site. atto-source.rs never runs
//! `on_start` and `tear_down`, so their hits are those of the native runtime.
#![cfg(all(unix, target_pointer_width = "64"))]
#[path = "support/nominal_guest.rs"]
mod nominal_guest;
use std::{
    fs,
    path::{Path, PathBuf},
    process::{Command, Output},
};

const COVERAGE: [&str; 2] = ["--emit-coverage-nominal-object-v1", "atto_cov_counters_v1"];
const CALLS: [&str; 2] = ["--emit-profile-nominal-object-v1", "atto_prof_calls_v1"];
const ACTORS: [&str; 3] = ["hooks", "members", "two-actors"];
/// Writes the counters when the program exits, also after a failure.
const DUMP: &str = r#"
#include <stdio.h>
#include <stdlib.h>
extern _Atomic long long COUNTERS[];
__attribute__((destructor)) static void dump(void) {
    FILE *file = fopen(getenv("HITS"), "w");
    if (!file) abort();
    for (int i = 0; i < COUNT; ++i) fprintf(file, "%lld\n", COUNTERS[i]);
    fclose(file);
}
"#;

struct Dir(PathBuf);
impl Drop for Dir {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}
fn dir(name: &str, source: &str) -> Dir {
    let path = std::env::temp_dir().join(format!("atto-counters-{name}-{}", std::process::id()));
    fs::create_dir(&path).expect("exclusive test directory");
    let path = path.canonicalize().unwrap();
    fs::write(path.join("p.atto"), source).unwrap();
    Dir(path)
}
fn fixture(name: &str) -> String {
    let base = Path::new(env!("CARGO_MANIFEST_DIR")).join("tests/fixtures/nominal-counters");
    fs::read_to_string(base.join(name)).unwrap()
}
fn run(dir: &Dir, tool: &str, args: &[&str]) -> Output {
    let hits = dir.0.join("hits");
    let mut command = Command::new(tool);
    command.current_dir(&dir.0).args(args).env("HITS", hits);
    // Built once for the programs of this process.
    command.env(
        "ATTO_RUNTIME_OBJECTS",
        concat!(env!("CARGO_TARGET_TMPDIR"), "/counters-runtime"),
    );
    command.output().unwrap()
}
fn ok(out: Output) {
    let error = String::from_utf8_lossy(&out.stderr);
    assert!(out.status.success(), "{error}");
}
/// The value of `name` in one site of the map.
fn field<'a>(site: &'a str, name: &str) -> &'a str {
    let rest = site.split_once(&format!("\"{name}\":")).expect(name).1;
    let rest = rest.strip_prefix('"').unwrap_or(rest);
    &rest[..rest.find(['"', ',', '}']).unwrap()]
}

/// An object with counters, and `key kind line:column` of each row of its map.
struct Counted {
    dir: Dir,
    rows: Vec<String>,
}
impl Counted {
    /// `each` is the number of counters of a row.
    fn new(name: &str, source: &str, [mode, symbol]: [&str; 2], each: usize) -> Self {
        let dir = dir(name, source);
        let args = [mode, "p.atto", "u/p.atto", "map.json", "-o", "guest.o"];
        ok(run(&dir, env!("CARGO_BIN_EXE_atto-llvm"), &args));
        let map = fs::read_to_string(dir.0.join("map.json")).unwrap();
        let (_, sites) = map.split_once("\"sites\":").unwrap();
        let row = |site: &str| {
            let key = field(site, "semantic_id").strip_prefix("u/p.atto::");
            let (kind, line) = (field(site, "kind"), field(site, "line"));
            format!("{} {kind} {line}:{}", key.unwrap(), field(site, "column"))
        };
        let rows: Vec<_> = sites.split('{').skip(1).map(row).collect();
        fs::write(dir.0.join("dump.c"), DUMP).unwrap();
        let (count, counters) = (rows.len() * each, format!("-DCOUNTERS={symbol}"));
        let count = format!("-DCOUNT={count}");
        ok(run(
            &dir,
            "clang",
            &["-c", &count, &counters, "dump.c", "-o", "dump.o"],
        ));
        Self { dir, rows }
    }
    fn hits(&self) -> Vec<u64> {
        let hits = fs::read_to_string(self.dir.0.join("hits")).unwrap();
        hits.lines().map(|hits| hits.parse().unwrap()).collect()
    }
    /// What a program without actors returns, `checked failure` if it fails.
    fn returned(&self) -> String {
        nominal_guest::link(
            &["guest.o", "dump.o"].map(|name| self.dir.0.join(name)),
            &self.dir.0.join("guest"),
        );
        let out = run(&self.dir, self.dir.0.join("guest").to_str().unwrap(), &[]);
        match out.status.code() {
            Some(0) => String::from_utf8(out.stdout).unwrap().trim().to_owned(),
            Some(nominal_guest::FAILED) => "checked failure".to_owned(),
            _ => panic!("{}", out.status),
        }
    }
}

#[test]
fn sites_and_hits_are_those_of_the_reference_compiler() {
    let base = Path::new(env!("CARGO_MANIFEST_DIR")).join("tests/fixtures/nominal-counters");
    let names = fs::read_dir(base).unwrap().filter_map(|file| {
        let name = file.unwrap().file_name().into_string().unwrap();
        name.strip_suffix(".atto").map(str::to_owned)
    });
    let names: Vec<_> = names
        .filter(|name| !ACTORS.contains(&name.as_str()))
        .collect();
    assert_eq!(names.len(), 14);
    for name in names {
        let source = fixture(&format!("{name}.atto"));
        let counted = Counted::new(&name, &source, COVERAGE, 1);
        let mut actual = counted.returned() + "\n";
        for (row, hits) in counted.rows.iter().zip(counted.hits()) {
            actual += &format!("{row} {hits}\n");
        }
        let expected = fixture(&format!("{name}.expected"));
        assert_eq!(actual, expected, "{name}");
        let plain = nominal_guest::run(&source).map(|value| value.to_string());
        let plain = plain.as_deref().unwrap_or("checked failure");
        assert_eq!(Some(plain), expected.lines().next(), "{name}");
    }
}

/// On the native runtime, with one worker thread and with four.
#[test]
fn actors_count_every_turn() {
    let builder =
        Path::new(env!("CARGO_MANIFEST_DIR")).join("../scripts/build-native-source-cli.sh");
    for name in ACTORS {
        let source = fixture(&format!("{name}.atto"));
        let counted = Counted::new(name, &source, COVERAGE, 1);
        let dir = &counted.dir;
        ok(run(dir, "ld", &["-r", "guest.o", "dump.o", "-o", "both.o"]));
        ok(run(
            dir,
            "bash",
            &[builder.to_str().unwrap(), "both.o", "program"],
        ));
        for carriers in ["1", "4"] {
            let program = dir.0.join("program/native-cli");
            ok(run(
                dir,
                program.to_str().unwrap(),
                &["--carriers", carriers, "--"],
            ));
            let rows = counted.rows.iter().zip(counted.hits());
            let rows: Vec<_> = rows.map(|(row, hits)| format!("{row} {hits}")).collect();
            let expected = fixture(&format!("{name}.expected"));
            assert_eq!(rows, expected.lines().collect::<Vec<_>>(), "{name}");
        }
    }
}

/// What the program returns, then the calls of each function that were entered,
/// returned and failed.
fn calls(name: &str, source: &str) -> (String, Vec<(String, [u64; 3])>) {
    let counted = Counted::new(&format!("calls-{name}"), source, CALLS, 3);
    let returned = counted.returned();
    let hits = counted.hits();
    let rows = counted.rows.iter().zip(hits.chunks(3)).map(|(row, hits)| {
        let key = row.split(' ').next().unwrap().to_owned();
        (key, hits.try_into().unwrap())
    });
    (returned, rows.collect())
}

#[test]
fn every_call_is_entered_once_and_ends() {
    for name in ["class", "early-return", "loops", "returned-match"] {
        let (returned, rows) = calls(name, &fixture(&format!("{name}.atto")));
        let expected = fixture(&format!("{name}.expected"));
        assert_eq!(Some(returned.as_str()), expected.lines().next(), "{name}");
        let entries = expected
            .lines()
            .filter_map(|row| row.split_once(" function "));
        let entries = entries.map(|(key, rest)| {
            (
                key.to_owned(),
                rest.rsplit(' ').next().unwrap().parse().unwrap(),
            )
        });
        let entries: Vec<_> = entries
            .map(|(key, hits): (_, u64)| (key, [hits, hits, 0]))
            .collect();
        assert_eq!(rows, entries, "{name}");
    }
    let source = "fnc pick(int n): int { if n > 1 { throw! new Error(\"no\"); } return n; }
fnc outer(int n): int { return pick(n) + 1; }
fnc never<T>(T a): T { return a; }
pub fnc main(): int { return outer(1) + outer(2) + outer(1); }
";
    let (returned, rows) = calls("throw", source);
    let rows: Vec<_> = rows
        .iter()
        .map(|(key, calls)| (key.as_str(), *calls))
        .collect();
    let expected = [
        ("main/0", [1, 0, 1]),
        ("never/1", [0, 0, 0]),
        ("outer/1", [2, 1, 1]),
        ("pick/1", [2, 1, 1]),
    ];
    assert_eq!(
        (returned.as_str(), rows.as_slice()),
        ("checked failure", &expected[..])
    );
}

#[test]
fn what_cannot_be_counted_is_refused_and_writes_nothing() {
    let module = "define module m as\n  pub fnc one(): int { return 1; }\nend\npub fnc main(): int { return m.one(); }\n";
    let actors = fixture("members.atto");
    for (name, source, [mode, _], error) in [
        ("module", module, COVERAGE, "E_COVERAGE_UNSUPPORTED"),
        ("actors", actors.as_str(), CALLS, "E_PROFILE_UNSUPPORTED"),
    ] {
        let dir = dir(&format!("refused-{name}"), source);
        let args = [mode, "p.atto", "p.atto", "map.json", "-o", "guest.o"];
        let out = run(&dir, env!("CARGO_BIN_EXE_atto-llvm"), &args);
        let text = String::from_utf8_lossy(&out.stderr);
        assert!(!out.status.success() && text.contains(error), "{text}");
        assert!(!dir.0.join("map.json").exists() && !dir.0.join("guest.o").exists());
    }
}
