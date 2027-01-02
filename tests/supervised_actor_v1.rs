//! Linux x86-64 native AOT profile: compile .atto, run ELF, compare both streams.
#![cfg(all(target_os = "linux", target_arch = "x86_64"))]
use std::{path::Path, process::Command};

#[test]
fn supervised_actor_native_lifecycle() {
    let dir = Path::new(env!("CARGO_MANIFEST_DIR")).join("tests/supervised-actor-v1");
    let status = Command::new("sh")
        .env("ATTO_LLVM_COMPILER", env!("CARGO_BIN_EXE_atto-llvm"))
        .arg(dir.join("check.sh"))
        .arg(dir.join("run.sh"))
        .status()
        .unwrap();
    assert!(status.success());
}

#[test]
fn output_failure_cannot_report_success() {
    let dir = Path::new(env!("CARGO_MANIFEST_DIR")).join("tests/supervised-actor-v1");
    let result = Command::new(dir.join("run.sh"))
        .env("ATTO_LLVM_COMPILER", env!("CARGO_BIN_EXE_atto-llvm"))
        .arg(dir.join("ordinary.atto"))
        .stdout(
            std::fs::File::options()
                .write(true)
                .open("/dev/full")
                .unwrap(),
        )
        .output()
        .unwrap();
    assert_eq!(result.status.code(), Some(1));
    assert_eq!(result.stderr, b"ready Concurrent\nsent\n");
}

#[test]
fn serial_counter_native_lifecycle() {
    let dir = Path::new(env!("CARGO_MANIFEST_DIR")).join("tests/supervised-actor-v1");
    let status = Command::new("sh")
        .env("ATTO_LLVM_COMPILER", env!("CARGO_BIN_EXE_atto-llvm"))
        .arg(dir.join("turns/check.sh"))
        .arg(dir.join("run.sh"))
        .status()
        .unwrap();
    assert!(status.success());
    let result = Command::new(dir.join("run.sh"))
        .env("ATTO_LLVM_COMPILER", env!("CARGO_BIN_EXE_atto-llvm"))
        .arg(dir.join("turns/counter.atto"))
        .stdout(
            std::fs::File::options()
                .write(true)
                .open("/dev/full")
                .unwrap(),
        )
        .output()
        .unwrap();
    assert_eq!(result.status.code(), Some(1));
    assert_eq!(result.stderr, b"ready Serial\nsent\n");
}
