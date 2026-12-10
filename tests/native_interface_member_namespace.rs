//! Production-compiler namespace regression: source admission only.
//! Run with: rustc --edition=2021 tests/native_interface_member_namespace.rs -o /tmp/atto-namespace-test
//!           /tmp/atto-namespace-test /path/to/oreslang-llvmc
use std::env;
use std::fs::{self, create_dir, read_dir, remove_dir_all};
use std::path::{Path, PathBuf};
use std::process::Command;
use std::time::{SystemTime, UNIX_EPOCH};

struct TestDir(PathBuf);
impl Drop for TestDir {
    fn drop(&mut self) { let _ = remove_dir_all(&self.0); }
}
impl TestDir {
    fn create() -> Self {
        let now = SystemTime::now().duration_since(UNIX_EPOCH).expect("clock").as_nanos();
        let path = env::temp_dir().join(format!("atto-interface-names-{}-{}", std::process::id(), now));
        create_dir(&path).expect("create private fixture directory");
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            fs::set_permissions(&path, fs::Permissions::from_mode(0o700)).expect("private fixture directory");
        }
        Self(path)
    }
}

fn check(compiler: &Path, root: &Path, name: &str, declarations: &str, accepted: bool) {
    let input = format!("define interface Probe as\n{declarations}\nend\npub fnc main(): int {{ return 42; }}\n");
    let path = root.join("probe.atto");
    fs::write(&path, &input).expect("write fixture");
    let result = Command::new(compiler).arg(&path).current_dir(root).output().expect("execute compiler");
    assert_eq!(fs::read_to_string(&path).unwrap(), input, "{name}: compiler modified fixture");
    assert_eq!(result.status.success(), accepted,
        "{name}: admission mismatch: status={:?}, stderr={}",
        result.status, String::from_utf8_lossy(&result.stderr));
    if accepted {
        assert!(result.stdout.starts_with(b"; ModuleID"),
            "{name}: accepted fixture did not emit LLVM IR");
    } else {
        assert!(result.stdout.iter().all(u8::is_ascii_whitespace),
            "{name}: rejected fixture emitted LLVM IR");
        assert!(String::from_utf8_lossy(&result.stderr).contains("TYPE_ONLY_DUPLICATE_MEMBER"),
            "{name}: wrong diagnostic: {}", String::from_utf8_lossy(&result.stderr));
    }
    assert_eq!(read_dir(root).unwrap().count(), 1,
        "{name}: compiler published an artifact during admission");
}

fn main() {
    let compiler = env::args_os().nth(1).expect("usage: namespace-test COMPILER");
    let compiler = PathBuf::from(compiler).canonicalize().expect("compiler exists");
    let root = TestDir::create();
    for (name, declarations, accepted) in [
        ("field-first collision", "x: int; fnc x(): int;", false),
        ("method-first collision", "fnc x(): int; x: int;", false),
        ("overloads then field", "fnc x(): int; fnc x(int arg): int; x: int;", false),
        ("duplicate field", "x: int; x: bool;", false),
        ("duplicate arity", "fnc x(): int; fnc x(): bool;", false),
        ("distinct arities", "fnc x(): int; fnc x(int arg): int;", true),
        ("field and distinct method", "x: int; fnc y(): int;", true),
        ("separate fields", "x: int; y: bool;", true),
    ] {
        check(&compiler, &root.0, name, declarations, accepted);
    }
    println!("ATTO_NATIVE_INTERFACE_MEMBER_NAMESPACE_PASS");
}
