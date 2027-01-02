//! A suspending call that is kept and awaited later (atto-spec,
//! `language/mutex-async-lease-and-suspension-v1.md`): the arguments are
//! evaluated once by the call, the body starts at the `await`, and a call that
//! is never awaited never runs. The first line of each fixture says what to
//! expect. The fixtures come from `atto-source.cranelift`, except
//! `trap_of_a_direct_call`, where nothing returns from the awaited function.
#[path = "support/nominal_guest.rs"]
mod nominal_guest;
use nominal_guest::compile;
use std::{
    fs,
    path::{Path, PathBuf},
    process::Command,
};

fn fixtures(kind: &str) -> Vec<(PathBuf, String)> {
    let folder = Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("tests/fixtures/held-calls-v1")
        .join(kind);
    let mut found = fs::read_dir(folder)
        .unwrap()
        .map(|entry| {
            let path = entry.unwrap().path();
            let source = fs::read_to_string(&path).unwrap();
            let expected = source.lines().next().unwrap();
            let expected = expected.strip_prefix("// ").unwrap().to_owned();
            (path, expected)
        })
        .collect::<Vec<_>>();
    found.sort();
    assert!(!found.is_empty());
    found
}

#[test]
fn a_call_that_cannot_be_kept_says_why() {
    for (path, reason) in fixtures("reject") {
        let source = fs::read_to_string(&path).unwrap();
        let error = compile(&source).expect_err(&path.display().to_string());
        assert!(error.contains(&reason), "{}: {error}", path.display());
    }
}

/// Links each program with the native runtime of this repository and runs it.
fn runs(path: &Path, expected: &str, cache: &Path) {
    let script =
        Path::new(env!("CARGO_MANIFEST_DIR")).join("../scripts/replay-native-nominal-source.py");
    let output = Command::new("python3")
        .arg(script)
        .arg("--platform=cli")
        .arg(path)
        .env("ATTO_LLVM_NOMINAL_COMPILER", env!("CARGO_BIN_EXE_atto-llvm"))
        .env("ATTO_LLVM_NOMINAL_CACHE", cache)
        .output()
        .unwrap();
    let (exit, prints) = expected.split_once(", prints ").unwrap_or((expected, ""));
    let stdout = String::from_utf8_lossy(&output.stdout);
    let mut lines = stdout.split_whitespace().collect::<Vec<_>>();
    lines.sort_unstable();
    assert_eq!(
        (output.status.code(), lines.join(" ").as_str()),
        (exit.strip_prefix("exit ").unwrap().parse().ok(), prints),
        "{}: {}",
        path.display(),
        String::from_utf8_lossy(&output.stderr)
    );
}

#[test]
fn kept_calls_run_when_they_are_awaited() {
    let cache = PathBuf::from(env!("CARGO_TARGET_TMPDIR")).join("held-calls");
    fs::create_dir_all(&cache).unwrap();
    let programs = fixtures("pass");
    // The first program builds the shared runtime objects for the others.
    runs(&programs[0].0, &programs[0].1, &cache);
    for group in programs[1..].chunks(4) {
        std::thread::scope(|scope| {
            for (path, expected) in group {
                scope.spawn(|| runs(path, expected, &cache));
            }
        });
    }
}
