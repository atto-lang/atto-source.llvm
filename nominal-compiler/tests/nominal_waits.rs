//! A call that waits or prints may stand anywhere in an expression. What the
//! programs of `fixtures/waits-v1` print is checked by
//! `scripts/test-native-programs.sh`; this checks that they compile in every mode.
#![cfg(all(unix, target_pointer_width = "64"))]
#[path = "support/nominal_guest.rs"]
mod nominal_guest;
use nominal_guest::compile;
use std::{fs, path::Path, process::Command};

#[test]
fn such_calls_compile_with_and_without_counters() {
    let programs = Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("../tests/fixtures/waits-v1/pass")
        .canonicalize()
        .unwrap();
    for name in ["printing", "waiting", "actors"] {
        let path = programs.join(name).with_extension("atto");
        let source = fs::read_to_string(&path).unwrap();
        let plain = compile(&source).unwrap_or_else(|why| panic!("{name}: {why}"));
        assert_eq!(compile(&source).unwrap(), plain, "{name}");

        let folder = std::env::temp_dir().join(format!("atto-waits-{name}-{}", std::process::id()));
        fs::create_dir(&folder).expect("exclusive test directory");
        let counted = Command::new(env!("CARGO_BIN_EXE_atto-llvm"))
            .arg("--emit-coverage-nominal-object-v1")
            .args([&path, Path::new("u/p.atto"), &folder.join("map.json")])
            .arg("-o")
            .arg(folder.join("p.o"))
            .output()
            .unwrap();
        fs::remove_dir_all(&folder).unwrap();
        let why = String::from_utf8_lossy(&counted.stderr);
        assert!(counted.status.success(), "{name}: {why}");
    }
}

/// Only one side of `? :` runs, and its rule against effects stays.
#[test]
fn a_value_conditional_still_has_no_effects() {
    let error = compile(
        r#"fnc noisy(int n): int { stdio.println("n"); return n; }
pub susp fnc main(): int {
  await process.sleep_async(1);
  val a = 1 > 2 ? noisy(1) : noisy(2);
  return a;
}
"#,
    )
    .unwrap_err();
    assert!(error.contains("E_IF_EFFECT"), "{error}");
}
