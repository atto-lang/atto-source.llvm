//! `--pthreads=N` changes how the compiler works, never what it makes.
use std::process::{Command, Output};

fn compiler(arguments: &[&str]) -> Output {
    Command::new(env!("CARGO_BIN_EXE_atto-llvm"))
        .args(arguments)
        .output()
        .unwrap()
}

/// Many functions, so that several threads have work.
fn program() -> String {
    let mut source = String::from("fnc f0(int a): int { return a + 1; }\n");
    for index in 1..40 {
        let before = index - 1;
        source += &format!(
            "fnc f{index}(int a): int {{ if a > {index} {{ return f{before}(a - 1); }} return f{before}(a) + {index}; }}\n"
        );
    }
    source + "pub fnc main(): int { return f39(3); }\n"
}

#[test]
fn every_count_gives_the_same_llvm_ir() {
    let dir = std::env::temp_dir()
        .canonicalize()
        .unwrap()
        .join(format!("atto-llvm-pthreads-{}", std::process::id()));
    std::fs::create_dir(&dir).unwrap();
    let source = dir.join("program.atto");
    std::fs::write(&source, program()).unwrap();
    let emit = |option: Option<&str>| {
        let output = dir.join("program.ll");
        let mut arguments: Vec<&str> = option.into_iter().collect();
        arguments.extend(["--emit-nominal-llvm-v1", source.to_str().unwrap(), "-o"]);
        arguments.push(output.to_str().unwrap());
        let made = compiler(&arguments);
        assert!(made.status.success(), "{made:?}");
        std::fs::read_to_string(output).unwrap()
    };
    let plain = emit(None);
    assert!(plain.matches("\ndefine ").count() >= 40, "{plain}");
    for threads in [1, 2, 4, 5, 256] {
        assert!(
            emit(Some(&format!("--pthreads={threads}"))) == plain,
            "{threads}"
        );
    }
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn a_bad_count_stops_the_compiler() {
    for option in [
        "--pthreads",
        "--pthreads=",
        "--pthreads=0",
        "--pthreads=257",
        "--pthreads=four",
    ] {
        let refused = compiler(&[option, "--check", "missing.atto"]);
        assert_eq!(refused.status.code(), Some(2), "{option}");
        assert!(refused.stdout.is_empty());
        let message = String::from_utf8(refused.stderr).unwrap();
        assert!(
            message.contains("E_PTHREADS: expected --pthreads=N"),
            "{message}"
        );
    }
}
