//! Compiles a program with `atto-llvm` and runs the native result.
//!
//! Every program is built with clang at `-O0` and `-O2` and linked with the
//! repository's native runtime. Both builds must agree.
use std::path::{Path, PathBuf};
use std::process::{Command, Output};
use std::sync::atomic::{AtomicU32, Ordering};
use std::sync::OnceLock;

const RUNTIME: [&str; 4] = [
    "NativeRecordRegion",
    "NativeIntArrayRegion",
    "NativeStringRegion",
    "NativeStringArrayCodec",
];
pub const FAILED: i32 = 3;
const HOST: &str = "#include <stdint.h>
#include <stdio.h>
extern int32_t oreslang_nominal_entry_v1(int64_t *);
int main(void) {
    int64_t value = 0;
    if (oreslang_nominal_entry_v1(&value) != 0) return 3;
    printf(\"%lld\\n\", (long long)value);
    return 0;
}
";

/// A folder of this test process. The compiler follows no links, so its path
/// is physical.
fn folder() -> &'static Path {
    static FOLDER: OnceLock<PathBuf> = OnceLock::new();
    FOLDER.get_or_init(|| {
        let path = Path::new(env!("CARGO_TARGET_TMPDIR"))
            .join(format!("nominal-guest-{}", std::process::id()));
        std::fs::create_dir_all(&path).unwrap();
        path.canonicalize().unwrap()
    })
}

/// A number for the next file name.
fn next() -> u32 {
    static NEXT: AtomicU32 = AtomicU32::new(0);
    NEXT.fetch_add(1, Ordering::Relaxed)
}

fn finish(command: &mut Command) -> Output {
    let output = command
        .output()
        .unwrap_or_else(|error| panic!("{command:?}: {error}"));
    assert!(
        output.status.code().is_some(),
        "{command:?} was killed: {}",
        output.status
    );
    output
}

fn clang(arguments: &[&str]) {
    let compiler = std::env::var("CC").unwrap_or_else(|_| "clang".into());
    let built = finish(Command::new(compiler).args(arguments));
    assert!(
        built.status.success(),
        "{arguments:?}\n{}",
        String::from_utf8_lossy(&built.stderr)
    );
}

fn text(path: &Path) -> &str {
    path.to_str().unwrap()
}

/// The runtime and the host, built once for all programs.
fn runtime() -> &'static [PathBuf] {
    static OBJECTS: OnceLock<Vec<PathBuf>> = OnceLock::new();
    OBJECTS.get_or_init(|| {
        let include = Path::new(env!("CARGO_MANIFEST_DIR")).join("../src/main/cpp");
        let host = folder().join("host.c");
        std::fs::write(&host, HOST).unwrap();
        let sources = RUNTIME
            .iter()
            .map(|name| include.join(format!("oreslang/runtime/{name}.c")))
            .chain([host]);
        sources
            .enumerate()
            .map(|(index, source)| {
                let object = folder().join(format!("runtime-{index}.o"));
                let nested = include.join("oreslang");
                clang(&[
                    "-O1",
                    "-pthread",
                    "-I",
                    text(&include),
                    "-I",
                    text(&nested),
                    "-c",
                    text(&source),
                    "-o",
                    text(&object),
                ]);
                object
            })
            .collect()
    })
}

/// The LLVM IR of a program, or what the compiler reported.
pub fn compile(source: &str) -> Result<Vec<u8>, String> {
    compile_package(source, &[])
}

/// Compiles `source` as `guest.atto` in a package with these other files.
pub fn compile_package(source: &str, others: &[(&str, &str)]) -> Result<Vec<u8>, String> {
    let package = folder().join(format!("package-{}", next()));
    std::fs::create_dir(&package).unwrap();
    let guest = package.join("guest.atto");
    let ir = package.join("guest.ll");
    std::fs::write(&guest, source).unwrap();
    if !others.is_empty() {
        let manifest = "[package]\nname = \"guest\"\nversion = \"0.0.0\"\n";
        std::fs::write(package.join(".atto.pkg.toml"), manifest).unwrap();
    }
    for (name, text) in others {
        let file = package.join(name);
        std::fs::create_dir_all(file.parent().unwrap()).unwrap();
        std::fs::write(file, text).unwrap();
    }
    let built = finish(
        Command::new(env!("CARGO_BIN_EXE_atto-llvm"))
            .arg("--emit-nominal-llvm-v1")
            .args([&guest, Path::new("-o"), &ir]),
    );
    if built.status.success() {
        Ok(std::fs::read(ir).unwrap())
    } else {
        Err(String::from_utf8_lossy(&built.stderr).into_owned())
    }
}

/// What `main` returned, or `None` after a checked guest failure. A crash is
/// not a checked failure and panics here.
#[allow(dead_code)] // not every test that includes this file runs programs so
pub fn run(source: &str) -> Option<i64> {
    run_package(source, &[])
}

/// `None` is a checked guest failure.
#[allow(dead_code)]
pub fn run_package(source: &str, others: &[(&str, &str)]) -> Option<i64> {
    let ir = compile_package(source, others).unwrap_or_else(|error| panic!("{source}\n{error}"));
    run_object(ir)
}

/// `None` is a checked guest failure.
#[allow(dead_code)]
pub fn run_object(ir: Vec<u8>) -> Option<i64> {
    print_ir(&ir).map(|text| text.trim().parse().unwrap())
}

/// Links objects that were compiled before with the runtime and the host.
#[allow(dead_code)]
pub fn link(objects: &[PathBuf], program: &Path) {
    let mut arguments = vec!["-pthread"];
    arguments.extend(objects.iter().chain(runtime()).map(|object| text(object)));
    arguments.extend(["-o", text(program)]);
    clang(&arguments);
}

/// Everything the program prints, ending with the value of `main`.
#[allow(dead_code)]
pub fn output(source: &str) -> String {
    print(source).expect("checked guest failure")
}

#[allow(dead_code)]
fn print(source: &str) -> Option<String> {
    print_ir(&compile(source).unwrap_or_else(|error| panic!("{source}\n{error}")))
}

fn print_ir(code: &[u8]) -> Option<String> {
    let ir = folder().join(format!("program-{}.ll", next()));
    std::fs::write(&ir, code).unwrap();
    let at = |level: &str| {
        let program = ir.with_extension(&level[1..]);
        let mut arguments = vec![level, "-pthread", "-Wno-override-module", text(&ir)];
        arguments.extend(runtime().iter().map(|object| text(object)));
        arguments.extend(["-o", text(&program)]);
        clang(&arguments);
        let ran = finish(&mut Command::new(&program));
        match ran.status.code() {
            Some(0) => Some(String::from_utf8(ran.stdout).unwrap()),
            Some(FAILED) => None,
            _ => panic!("{level} {} {}", ran.status, ir.display()),
        }
    };
    let (optimized, plain) = std::thread::scope(|threads| {
        let plain = threads.spawn(|| at("-O0"));
        (at("-O2"), plain.join().unwrap())
    });
    assert_eq!(plain, optimized, "-O0 and -O2 differ: {}", ir.display());
    plain
}
