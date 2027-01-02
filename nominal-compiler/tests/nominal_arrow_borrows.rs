//! `a <- b` borrows an object and `a <- take! b` moves it (atto-spec,
//! `decisions/2026-12-31-arrow-borrows.md`). The `contract-` programs are those
//! of `contracts/arrow-borrow-v1.json` in atto-platform-conformance. The first
//! line of each program is its result, or a part of the error.
#[path = "support/nominal_guest.rs"]
mod nominal_guest;
use nominal_guest::{compile, run};
use std::{
    fs,
    path::{Path, PathBuf},
    process::Command,
    thread,
};

fn programs(kind: &str) -> Vec<(String, String, String)> {
    let folder = PathBuf::from(env!("CARGO_MANIFEST_DIR"))
        .join("tests/fixtures/arrow-borrow-v1")
        .join(kind);
    let mut found = fs::read_dir(folder)
        .unwrap()
        .map(|entry| {
            let path = entry.unwrap().path();
            let source = fs::read_to_string(&path).unwrap();
            let expected = source.lines().next().unwrap();
            let expected = expected.strip_prefix("// ").unwrap().to_owned();
            (path.display().to_string(), expected, source)
        })
        .collect::<Vec<_>>();
    found.sort();
    assert!(!found.is_empty());
    found
}

#[test]
fn a_local_lends_moves_and_is_set_again() {
    // Every program is linked with a C host, so run several at a time.
    let programs = programs("pass");
    let threads = thread::available_parallelism().map_or(1, |count| count.get().min(8));
    thread::scope(|scope| {
        for part in programs.chunks(programs.len().div_ceil(threads)) {
            scope.spawn(move || {
                for (path, expected, source) in part {
                    assert_eq!(run(source), Some(expected.parse().unwrap()), "{path}");
                }
            });
        }
    });
}

#[test]
fn an_unproved_loan_or_an_unmarked_move_is_an_error() {
    for (path, expected, source) in programs("reject") {
        let error = compile(&source).expect_err(&path);
        assert!(error.contains(&expected), "{path}: {error}");
    }
}

/// Links a program with the native runtime of this repository and runs it.
fn run_with_scheduler(path: &str, expected: &str, cache: &Path) {
    let script =
        Path::new(env!("CARGO_MANIFEST_DIR")).join("../scripts/replay-native-nominal-source.py");
    let output = Command::new("python3")
        .arg(script)
        .args(["--platform=cli", path])
        .env(
            "ATTO_LLVM_NOMINAL_COMPILER",
            env!("CARGO_BIN_EXE_atto-llvm"),
        )
        .env("ATTO_LLVM_NOMINAL_CACHE", cache)
        .output()
        .unwrap();
    assert_eq!(
        output.status.code(),
        Some(expected.parse().unwrap()),
        "{path}: {output:?}"
    );
}

#[test]
fn a_local_set_around_an_await_keeps_its_value() {
    let cache = PathBuf::from(env!("CARGO_TARGET_TMPDIR")).join("arrow-borrows");
    fs::create_dir_all(&cache).unwrap();
    let programs = programs("suspend");
    // The first program builds the shared runtime objects for the others.
    run_with_scheduler(&programs[0].0, &programs[0].1, &cache);
    for group in programs[1..].chunks(4) {
        thread::scope(|scope| {
            for (path, expected, _) in group {
                scope.spawn(|| run_with_scheduler(path, expected, &cache));
            }
        });
    }
}
