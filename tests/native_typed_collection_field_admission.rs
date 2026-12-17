//! Real compiler admission, not List/Vector implementation or guest parity.
use std::fs;
use std::path::{Path, PathBuf};
use std::process::{Command, Output};
use std::time::{SystemTime, UNIX_EPOCH};

const DIAG: &str = "E_NATIVE_COLLECTION_FIELD_UNSUPPORTED:";
const PRELUDE: &str = "define class LoanItem as pub let int number = 21; end\n";
const MAIN: &str = "pub fnc main(): int { return 42; }\n";

struct Temp(PathBuf);
impl Drop for Temp {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

fn compile(compiler: &Path, work: &Path, program: &str) -> Output {
    let source = work.join("witness.atto");
    fs::write(&source, program).expect("write exact fixture");
    Command::new(compiler)
        .arg(source)
        .current_dir(work)
        .output()
        .expect("run compiler")
}

fn main() {
    let args: Vec<_> = std::env::args_os().collect();
    assert_eq!(args.len(), 3, "expected compiler and clang paths");
    let compiler = fs::canonicalize(&args[1]).expect("compiler path");
    let clang = fs::canonicalize(&args[2]).expect("clang path");
    let stamp = SystemTime::now().duration_since(UNIX_EPOCH).expect("clock").as_nanos();
    let temp = Temp(std::env::temp_dir().join(format!("atto-native-collection-{}-{stamp}", std::process::id())));
    fs::create_dir(&temp.0).expect("create isolated temporary directory");

    let mut denied = 0;
    for family in ["List", "Vector"] {
        for qualifier in ["val", "let mut", "final"] {
            for element in ["int", "LoanItem"] {
                let program = format!("{PRELUDE}define class Holder as pub {qualifier} {family}<{element}> items; end\n{MAIN}");
                let result = compile(&compiler, &temp.0, &program);
                assert_eq!(result.status.code(), Some(1), "{program}: {result:?}");
                assert!(result.stdout.is_empty(), "rejected source emitted IR");
                assert!(String::from_utf8_lossy(&result.stderr).contains(DIAG), "{program}: {result:?}");
                denied += 1;
            }
        }
    }
    for family in ["List", "Vector"] {
        let result = compile(&compiler, &temp.0, &format!("pub fnc {family}(): int {{ return 42; }}"));
        assert_eq!(result.status.code(), Some(1), "{result:?}");
        assert!(result.stdout.is_empty());
        let stderr = String::from_utf8_lossy(&result.stderr);
        assert!(!stderr.contains(DIAG) && stderr.contains("E_PRELUDE_SPOOF: callable cannot replace compiler-owned core identity"), "{stderr}");
    }

    let positives = [
        MAIN.to_owned(),
        format!("{PRELUDE}pub fnc main(): int {{ val LoanItem item = new LoanItem(); return item.number + 21; }}"),
        "define class Holder as pub val int number; end\npub fnc main(): int { val Holder h = new Holder(42); return h.number; }".to_owned(),
    ];
    for program in &positives {
        let result = compile(&compiler, &temp.0, program);
        assert!(result.status.success() && !result.stdout.is_empty() && result.stderr.is_empty(), "{program}: {result:?}");
        let ir = temp.0.join("guest.ll");
        let exe = temp.0.join("guest");
        fs::write(&ir, result.stdout).expect("write guest IR");
        let link = Command::new(&clang)
            .args(["-O1", "-x", "ir"])
            .arg(&ir)
            .arg("-o")
            .arg(&exe)
            .output()
            .expect("run clang");
        assert!(link.status.success(), "{link:?}");
        let guest = Command::new(&exe).output().expect("run guest");
        assert_eq!(guest.status.code(), Some(42), "{guest:?}");
        assert!(guest.stdout.is_empty() && guest.stderr.is_empty(), "{guest:?}");
    }
    println!("NATIVE_COLLECTION_FIELD_ADMISSION_PASS denied={denied} reserved=2 guest={}", positives.len());
}
