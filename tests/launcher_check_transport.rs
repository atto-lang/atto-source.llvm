use std::{fs, process::Command, time::{SystemTime, UNIX_EPOCH}};

#[test]
fn launcher_check_has_exact_verdicts_and_no_artifacts() {
    let root = std::env::temp_dir().join(format!(
        "atto-llvm-check-{}-{}", std::process::id(),
        SystemTime::now().duration_since(UNIX_EPOCH).unwrap().as_nanos()
    ));
    fs::create_dir(&root).unwrap();
    struct Cleanup(std::path::PathBuf);
    impl Drop for Cleanup {
        fn drop(&mut self) { let _ = fs::remove_dir_all(&self.0); }
    }
    let _cleanup = Cleanup(root.clone());
    let cases = [
        ("valid.atto", "pub fnc main(): int { return 42; }", 0),
        ("invalid.atto", "pub fnc main(): int { return true; }", 1),
        ("unknown.atto", "pub fnc main(): int { return missing_symbol; }", 1),
        ("module.atto", "define module Billing as\n pub fnc identity(int v): int { return v; }\nend\npub fnc main(): int { return 42; }", 0),
    ];
    let run = |args: &[&str]| Command::new(env!("CARGO_BIN_EXE_atto-llvm"))
        .current_dir(&root).args(args).output().unwrap();
    for (name, source, status) in cases {
        fs::write(root.join(name), source).unwrap();
        let direct = run(&["--check", name]);
        let forwarded = run(&["--permission-check=runtime", "--check", name]);
        assert_eq!(direct.status.code(), Some(status), "{direct:?}");
        assert_eq!(forwarded.status.code(), Some(status), "{forwarded:?}");
        assert_eq!(direct.stdout, forwarded.stdout);
        assert_eq!(direct.stderr, forwarded.stderr);
    }
    for args in [
        vec!["--permission-check=runtime", "--check", "valid.atto", "-o", "out"],
        vec!["--permission-check=runtime", "valid.atto", "-o", "out"],
        vec!["--permission-check=runtime", "--allow-all", "--check", "valid.atto"],
        vec!["--check", "missing.atto"],
        vec!["--check", "valid.atto", "--emit-llvm"],
    ] {
        assert_eq!(run(&args).status.code(), Some(2), "{args:?}");
    }
    assert_eq!(fs::read_dir(&root).unwrap().count(), cases.len());
}
