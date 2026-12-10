//! Actual oreslang-llvmc admission test: native structural shapes fail closed.
//! No mocks, no private-source mirroring, and no Python. An actual scalar
//! source must compile to LLVM IR before a negative admission can pass.
use std::fs::{self, read_dir};
use std::path::{Path, PathBuf};
use std::process::Command;
use std::time::{SystemTime, UNIX_EPOCH};

struct TestDir(PathBuf);
impl Drop for TestDir {
    fn drop(&mut self) { let _ = fs::remove_dir_all(&self.0); }
}
impl TestDir {
    fn create() -> Self {
        let nanos = SystemTime::now().duration_since(UNIX_EPOCH).expect("clock").as_nanos();
        let dir = std::env::temp_dir().join(format!("oreslang-structural-{}-{}", std::process::id(), nanos));
        fs::create_dir(&dir).expect("create temporary test directory");
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            fs::set_permissions(&dir, fs::Permissions::from_mode(0o700)).expect("secure test directory");
        }
        Self(dir)
    }
}
fn compile(compiler: &Path, tmp: &Path, input: &str) -> std::process::Output {
    let source = tmp.join("probe.ores");
    fs::write(&source, input).expect("write fixture");
    let result = Command::new(compiler).arg(&source)
        .current_dir(tmp).output().expect("execute real native compiler");
    assert_eq!(fs::read_to_string(&source).expect("read fixture"), input, "compiler modified source");
    let unexpected:Vec<_> = read_dir(tmp).expect("list artifacts")
        .map(|e| e.expect("directory entry").file_name())
        .filter(|name| name != "probe.ores").collect();
    assert!(unexpected.is_empty(), "compiler published artifacts during admission: {:?}", unexpected);
    result
}
fn main() {
    let compiler = std::env::args_os().nth(1).expect("usage: native_structural_shape_failclosed COMPILER_PATH");
    let compiler = PathBuf::from(compiler).canonicalize().expect("compiler must exist");
    let tmp = TestDir::create();
    let positive = compile(&compiler, &tmp.0, "pub fnc main(): int { return 42; }\n");
    assert!(positive.status.success() && positive.stdout.starts_with(b"; ModuleID"),
        "real scalar control must emit LLVM ModuleID: status={:?}, stderr={}",
        positive.status, String::from_utf8_lossy(&positive.stderr));
    for (name, src) in [
        ("type-first contextual name", "fnc identity(int structural):int{return structural;} pub fnc main():int{return identity(42);}\n"),
        ("name-first contextual name", "fnc identity(structural:int):int{return structural;} pub fnc main():int{return identity(42);}\n"),
    ] {
        let result = compile(&compiler, &tmp.0, src);
        assert!(result.status.success() && result.stdout.starts_with(b"; ModuleID") && result.stderr.is_empty(),
            "{name}: contextual identifier failed: {}", String::from_utf8_lossy(&result.stderr));
    }
    let probes = [
        ("interface parameter", "define interface HasId\n id:int;\nend\nfnc take(structural HasId v):int{return v.id;}\n"),
        ("inline record parameter", "fnc take(structural { id:int } v):int{return v.id;}\n"),
        ("named shape pattern", "fnc main():int { match 1 over on structural HasId v -> { return 1; } on _ -> { return 0; } end }\n"),
        ("inline shape pattern", "fnc main():int { match 1 over on structural { id:int } v -> { return 1; } on _ -> { return 0; } end }\n"),
        ("tuple parameter", "fnc take(structural Tuple<int,string> v):int{return v[0];}\n"),
        ("tuple pattern", "fnc main():int { match 1 over on structural (int,int) v -> { return 1; } on _ -> { return 0; } end }\n"),
        ("actor parameter", "actor fnc take(structural { id:int } v):int{return 1;}\n")
    ];
    for (name, src) in probes {
        let output = compile(&compiler, &tmp.0, src);
        assert_eq!(output.status.code(), Some(1), "{name}: expected controlled compiler denial");
        assert!(output.stdout.is_empty(), "{name}: emitted output on rejection");
        assert!(!output.stderr.is_empty(), "{name}: missing diagnostic");
    }
    // Distinguish a compiler-owned unsupported-structural diagnostic from
    // accidental generic parser failure. These exact constructs must reject
    // after recognizing their intended syntactic position.
    let specific = [
        ("callable", "structural fnc main(): int { return 1; }\n", "native structural callable requires"),
        ("routine callable", "structural routine main(): int { return 1; }\n", "native structural callable requires"),
        ("parameter", "fnc check(structural Shape s): int { return 1; }\n", "native structural parameter requires"),
        ("routine parameter", "routine check(structural Shape s): int { return 1; }\n", "native structural parameter requires"),
        ("name-first parameter", "fnc check(s: structural Shape):int{return 1;}\n", "native structural parameter requires"),
        ("name-first routine", "routine check(s: structural Shape):int{return 1;}\n", "native structural parameter requires"),
        ("borrow parameter", "fnc check(borrow structural Shape s):int{return 1;}\n", "native structural parameter requires"),
        ("mutable borrow parameter", "fnc check(borrow mut structural Shape s):int{return 1;}\n", "native structural parameter requires"),
        ("name-first borrow parameter", "fnc check(s: borrow structural Shape):int{return 1;}\n", "native structural parameter requires"),
        ("attached bang borrow parameter", "fnc check(s: borrow! mut structural Shape):int{return 1;}\n", "native structural parameter requires"),
        ("procedural match", "pub fnc main(): int { do match 1 over on structural { id:int } v -> { return 1; } on _ -> { return 0; } end return 1; }\n", "native structural match expression requires"),
        ("value match", "pub fnc main(): int { return match 1 over on structural { id:int } v -> { return 1; } on _ -> { return 0; } end; }\n", "native structural match expression requires"),
    ];
    for (name, src, expected) in specific {
        let output = compile(&compiler, &tmp.0, src);
        assert_eq!(output.status.code(), Some(1), "{name}: expected compiler-owned rejection");
        assert!(output.stdout.is_empty(), "{name}: emitted LLVM IR on rejection");
        assert!(String::from_utf8_lossy(&output.stderr).contains(expected),
                "{name}: wrong or generic diagnostic: {}", String::from_utf8_lossy(&output.stderr));
    }
    // Staging the readonly shape grammar must not admit any new runtime ABI.
    // Check both field/method declaration orders, and retain method overloads.
    let methods = compile(&compiler, &tmp.0,
        "define interface MethodOnly as\n fnc get():int;\n fnc get(int x):int;\nend\npub fnc main():int{return 42;}\n");
    assert!(methods.status.success() && methods.stdout.starts_with(b"; ModuleID"),
        "existing method overload control failed: {}", String::from_utf8_lossy(&methods.stderr));
    let mut shape_cases: Vec<(&str, String, &str)> = vec![
        ("single field", "define interface Shape as\n id:int;\nend\npub fnc main():int{return 42;}\n".into(),
            "STRUCTURAL_DECLARATION_LOWERING_PENDING"),
        ("braced fields", "define interface Shape { id:int; active:bool; }\npub fnc main():int{return 42;}\n".into(),
            "STRUCTURAL_DECLARATION_LOWERING_PENDING"),
        ("duplicate field", "define interface Shape as\n id:int;\n id:bool;\nend\npub fnc main():int{return 42;}\n".into(),
            "TYPE_ONLY_DUPLICATE_MEMBER"),
        ("field then method", "define interface Shape as\n id:int;\n fnc id():int;\nend\npub fnc main():int{return 42;}\n".into(),
            "TYPE_ONLY_DUPLICATE_MEMBER"),
        ("method then field", "define interface Shape as\n fnc id():int;\n id:int;\nend\npub fnc main():int{return 42;}\n".into(),
            "TYPE_ONLY_DUPLICATE_MEMBER"),
        ("overloads then field", "define interface Shape as\n fnc id():int;\n fnc id(int x):int;\n id:int;\nend\npub fnc main():int{return 42;}\n".into(),
            "TYPE_ONLY_DUPLICATE_MEMBER"),
        ("duplicate method slot", "define interface Shape as\n fnc id():int;\n fnc id():bool;\nend\npub fnc main():int{return 42;}\n".into(),
            "TYPE_ONLY_DUPLICATE_MEMBER"),
        ("distinct mixed members", "define interface Shape as\n id:int;\n fnc get():int;\nend\npub fnc main():int{return 42;}\n".into(),
            "STRUCTURAL_DECLARATION_LOWERING_PENDING"),
        ("void field", "define interface Shape as\n id:void;\nend\npub fnc main():int{return 42;}\n".into(),
            "TYPE_ONLY_UNSUPPORTED_TYPE"),
    ];
    for count in [16, 17] {
        let mut src = String::from("define interface Shape as\n");
        for i in 0..count { src.push_str(&format!(" field{i}:int;\n")); }
        src.push_str("end\npub fnc main():int{return 42;}\n");
        shape_cases.push((if count == 16 {"field limit"} else {"field limit + 1"}, src,
            if count == 16 {"STRUCTURAL_DECLARATION_LOWERING_PENDING"} else {"STRUCTURAL_FIELD_BUDGET"}));
    }
    for (name, src, expected) in &shape_cases {
        let output = compile(&compiler, &tmp.0, src);
        assert_eq!(output.status.code(), Some(1), "{name}: expected compiler-owned rejection");
        assert!(output.stdout.is_empty(), "{name}: emitted LLVM IR");
        assert!(String::from_utf8_lossy(&output.stderr).contains(expected),
            "{name}: wrong diagnostic: {}", String::from_utf8_lossy(&output.stderr));
    }
    println!("STRUCTURAL_STAGING_PASS method_overloads=1 fail_closed_fields={}", shape_cases.len());
    println!("PASS: 3 scalar positives, {} fail-closed shapes, {} owned diagnostics", probes.len(), specific.len());
}
