use std::fs;
use std::process::{Command, Output};
use std::time::{SystemTime, UNIX_EPOCH};

fn run(binary: &str, args: &[&str]) -> Output {
    Command::new(binary).args(args).output().expect("execute compiler")
}

struct Scratch(std::path::PathBuf);
impl Drop for Scratch {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

#[test]
fn qualified_llvm_alias_preserves_observations() {
    let canonical = env!("CARGO_BIN_EXE_attoc-llvm");
    let legacy = env!("CARGO_BIN_EXE_atto-llvm");
    let id = SystemTime::now().duration_since(UNIX_EPOCH).unwrap().as_nanos();
    let dir = Scratch(std::env::temp_dir().join(format!("atto-llvm-alias-{}-{id}", std::process::id())));
    fs::create_dir(&dir.0).unwrap();
    let input = dir.0.join("source é.atto");
    let invalid = dir.0.join("invalid.atto");
    let output = dir.0.join("output é.ll");
    fs::write(&input, "pub fnc main(): int { return 42; }\n").unwrap();
    fs::write(&invalid, "pub fnc main(): int { return ; }\n").unwrap();
    let input = input.to_str().unwrap();
    let invalid = invalid.to_str().unwrap();
    let output = output.to_str().unwrap();
    let cases: &[(&[&str], bool)] = &[
        (&[], false),
        (&["--help"], false),
        (&["--version"], false),
        (&["--venv-compiler-facts-v1"], true),
        (&["--venv-compiler-facts-v1", "extra"], false),
        (&[input, "-o"], false),
        (&[input, "-o", output, "--unknown"], false),
        (&[invalid, "-o", output, "--emit-llvm"], false),
    ];
    for (args, success) in cases {
        let a = run(canonical, args);
        let b = run(legacy, args);
        assert_eq!(a.status.code(), b.status.code(), "{args:?}");
        assert_eq!(a.status.success(), *success, "{args:?}");
        assert_eq!(a.stdout, b.stdout, "{args:?}");
        assert_eq!(a.stderr, b.stderr, "{args:?}");
        assert!(!std::path::Path::new(output).exists());
    }
    let args = [input, "-o", output, "--emit-llvm"];
    let a = run(canonical, &args);
    assert!(a.status.success(), "{}", String::from_utf8_lossy(&a.stderr));
    let ir = fs::read(output).unwrap();
    assert!(String::from_utf8_lossy(&ir).contains("define i32 @main"));
    fs::remove_file(output).unwrap();
    let b = run(legacy, &args);
    assert_eq!(a.status.code(), b.status.code());
    assert_eq!(a.stdout, b.stdout);
    assert_eq!(a.stderr, b.stderr);
    assert_eq!(fs::read(output).unwrap(), ir);
}
