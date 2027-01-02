//! A call gives its declared result and `await` opens one `Future` of it
//! (atto-spec `decisions/2027-01-02-await-opens-one-future.md`). Here the programs
//! are compiled; `scripts/test-native-programs.sh` also runs them.
use std::{fs, path::PathBuf, process::Command};

fn compile(path: &PathBuf) -> (bool, String) {
    let name = path.file_stem().unwrap().to_str().unwrap();
    let output = PathBuf::from(env!("CARGO_TARGET_TMPDIR")).join(format!("await-{name}.ll"));
    let run = Command::new(env!("CARGO_BIN_EXE_atto-llvm"))
        .arg(path)
        .arg("-o")
        .arg(output)
        .arg("--emit-llvm")
        .output()
        .unwrap();
    (run.status.success(), String::from_utf8(run.stderr).unwrap())
}
fn programs(kind: &str) -> Vec<PathBuf> {
    let folder = PathBuf::from(env!("CARGO_MANIFEST_DIR"))
        .join("../tests/fixtures/await-one-future-v1")
        .join(kind);
    let mut found = fs::read_dir(folder)
        .unwrap()
        .map(|entry| entry.unwrap().path())
        .collect::<Vec<_>>();
    found.sort();
    assert!(!found.is_empty());
    found
}

#[test]
fn await_opens_one_future_and_only_a_plain_value_gives_a_warning() {
    for path in programs("pass") {
        let (accepted, said) = compile(&path);
        assert!(accepted, "{}: {said}", path.display());
        assert_eq!(
            said.contains("warning[redundant_await]"),
            path.ends_with("redundant_await.atto"),
            "{}: {said}",
            path.display()
        );
    }
}

#[test]
fn a_wrong_use_says_why() {
    for path in programs("reject") {
        let source = fs::read_to_string(&path).unwrap();
        let expected = source.lines().next().unwrap();
        let expected = expected.strip_prefix("// expect: ").unwrap();
        let (accepted, said) = compile(&path);
        assert!(
            !accepted && said.contains(expected),
            "{}: {said}",
            path.display()
        );
    }
}
