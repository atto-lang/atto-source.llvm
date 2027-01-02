use std::{fs, process::Command, time::{SystemTime, UNIX_EPOCH}};

#[test]
fn file_local_modules_lower_real_qualified_calls_and_reject_escape() {
    let root = std::env::temp_dir().join(format!("atto-module-{}-{}",
        std::process::id(), SystemTime::now().duration_since(UNIX_EPOCH).unwrap().as_nanos()));
    fs::create_dir(&root).unwrap();
    struct Cleanup(std::path::PathBuf);
    impl Drop for Cleanup { fn drop(&mut self) { let _ = fs::remove_dir_all(&self.0); } }
    let _cleanup = Cleanup(root.clone());
    let run = |args: &[&str]| Command::new(env!("CARGO_BIN_EXE_atto-llvm"))
        .current_dir(&root).args(args).output().unwrap();
    let cases = [
        ("define module Billing as pub fnc identity(int v): int { return v; } end pub fnc main(): int { return Billing.identity(42); }", 42),
        ("define module A as pub fnc f(int v): int { return v + 1; } end define module B as pub fnc f(int v): int { return v * 2; } end pub fnc main(): int { return A.f(B.f(20)) + 1; }", 42),
        ("define pub module A as fnc hidden(): int { return 3; } pub fnc f(): int { return 42; } end pub fnc main(): int { return A.f(); }", 42),
        ("define module A.b as fnc one(): int { return 1; } pub fnc f(int v): int { if v > 0 { return v + one(); } return 0; } end pub fnc main(): int { return A.b.f(41); }", 42),
        ("define module A.b { pub fnc f(): int { return 40; } } define module A { pub fnc b(): int { return 2; } } pub fnc main(): int { return A.b.f() + A.b(); }", 42),
        ("fnc extra(): int { return 2; } define module A { pub fnc f(): int { return 40; } } pub fnc main(): int { return A.f() + extra(); }", 42),
    ];
    for (i, (source, expected)) in cases.iter().enumerate() {
        let file = format!("positive{i}.atto");
        let exe = format!("guest{i}");
        fs::write(root.join(&file), source).unwrap();
        let checked = run(&["--permission-check=runtime", "--check", &file]);
        assert_eq!(checked.status.code(), Some(0), "{checked:?}");
        assert!(!root.join(&exe).exists());
        let built = run(&[&file, "-o", &exe]);
        assert_eq!(built.status.code(), Some(0), "{built:?}");
        assert_eq!(Command::new(root.join(&exe)).status().unwrap().code(), Some(*expected));
    }
    let negatives = [
        "define module A.b { fnc f(): int { return 42; } } pub fnc main(): int { return A.b.f(); }",
        "define module A.b { pub fnc f(): int { return 42; } } pub fnc main(): int { const A = 1; return A.b.f(); }",
        "define module A.b as pub fnc f(): int { return 42; } } pub fnc main(): int { return A.b.f(); }",
        "define module A as fnc f(): int { return 42; } end pub fnc main(): int { return A.f(); }",
        "define module A as pub fnc f(): int { return 42; } end pub fnc main(): int { return f(); }",
        "define module A as pub fnc f(): int { return true; } end pub fnc main(): int { return 42; }",
        "define module A as pub fnc f(): int { return 42; } pub fnc f(): int { return 0; } end pub fnc main(): int { return 42; }",
        "define module A as end define module A as end pub fnc main(): int { return 42; }",
        "define module A as pub fnc f(): int { return x; } end pub fnc main(): int { return 42; }",
        "define module A as pub fnc f(): int { return 42; } end pub fnc main(): int { return B.f(); }",
        "define module A as pub fnc f(int x): int { return x; } end pub fnc main(): int { return A.f(true); }",
        "define module A as pub let int v = 42; end pub fnc main(): int { return 42; }",
    ];
    for (i, source) in negatives.iter().enumerate() {
        let file = format!("negative{i}.atto");
        let exe = format!("negative{i}");
        fs::write(root.join(&file), source).unwrap();
        let checked = run(&["--permission-check=runtime", "--check", &file]);
        assert!(matches!(checked.status.code(), Some(1 | 2)), "{checked:?}");
        let built = run(&[&file, "-o", &exe]);
        assert!(!built.status.success(), "{built:?}");
        assert!(!root.join(&exe).exists());
    }
}
