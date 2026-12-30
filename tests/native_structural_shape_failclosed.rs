//! Real oreslang-llvmc structural-width contract.
//! No mocks, no private-source mirroring, no Python, and no runtime reflection.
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
        let nanos = SystemTime::now().duration_since(UNIX_EPOCH)
            .expect("clock").as_nanos();
        let dir = std::env::temp_dir().join(format!(
            "oreslang-structural-{}-{}", std::process::id(), nanos));
        fs::create_dir(&dir).expect("create temporary test directory");
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            fs::set_permissions(&dir, fs::Permissions::from_mode(0o700))
                .expect("secure test directory");
        }
        Self(dir)
    }
}

fn compile(compiler: &Path, tmp: &Path, input: &str) -> std::process::Output {
    let source = tmp.join("probe.ores");
    fs::write(&source, input).expect("write fixture");
    let result = Command::new(compiler).arg(&source)
        .current_dir(tmp).output().expect("execute real native compiler");
    assert_eq!(fs::read_to_string(&source).expect("read fixture"), input,
        "compiler modified source");
    let unexpected: Vec<_> = read_dir(tmp).expect("list artifacts")
        .map(|e| e.expect("directory entry").file_name())
        .filter(|name| name != "probe.ores").collect();
    assert!(unexpected.is_empty(),
        "compiler published artifacts during admission: {:?}", unexpected);
    result
}

fn structural_positive() -> &'static str {
    r#"define interface PointLike as
  x: int;
  y: int;
end

define class Point3d as
  pub val int x: 1;
  pub val int y: 2;
  pub val int z: 3;
end

fnc sum(structural PointLike point): int {
  return point.x + point.y;
}

pub fnc main(): int {
  let Point3d point = new Point3d();
  return sum(point);
}
"#
}

fn run_native(clang: &Path, tmp: &Path, ir: &[u8], expected: i32) {
    let ll = tmp.join("structural.ll");
    let exe = tmp.join(if cfg!(windows) {
        "structural-native.exe"
    } else {
        "structural-native"
    });
    fs::write(&ll, ir).expect("write structural LLVM IR");
    for opt in ["-O0", "-O2"] {
        let build = Command::new(clang)
            .arg(opt).arg(&ll).arg("-o").arg(&exe)
            .current_dir(tmp).output().expect("execute clang");
        assert!(build.status.success(),
            "clang rejected structural LLVM IR: status={:?}, stderr={}",
            build.status, String::from_utf8_lossy(&build.stderr));
        let run = Command::new(&exe).current_dir(tmp)
            .output().expect("execute structural native binary");
        assert_eq!(run.status.code(), Some(expected),
            "width-subtyped structural native program {opt}: stderr={}",
            String::from_utf8_lossy(&run.stderr));
    }
    fs::remove_file(&ll).expect("remove structural LLVM IR");
    fs::remove_file(&exe).expect("remove structural native binary");
}

fn main() {
    let mut args = std::env::args_os().skip(1);
    let compiler = args.next()
        .expect("usage: native_structural_shape_failclosed COMPILER_PATH [CLANG_PATH]");
    let compiler = PathBuf::from(compiler).canonicalize()
        .expect("compiler must exist");
    let clang = args.next().map(PathBuf::from);

    let tmp = TestDir::create();
    let scalar = compile(&compiler, &tmp.0,
        "pub fnc main(): int { return 42; }\n");
    assert!(scalar.status.success() && scalar.stdout.starts_with(b"; ModuleID"),
        "real scalar control must emit LLVM ModuleID: status={:?}, stderr={}",
        scalar.status, String::from_utf8_lossy(&scalar.stderr));

    // Contextual 'structural' is an ordinary identifier in a name slot.
    // Both legal spellings must pass an actual compiler control.
    for (name, src) in [
        ("type-first contextual name", "fnc identity(int structural):int{return structural;} pub fnc main():int{return identity(42);}\n"),
        ("name-first contextual name", "fnc identity(structural:int):int{return structural;} pub fnc main():int{return identity(42);}\n"),
    ] {
        let result = compile(&compiler, &tmp.0, src);
        assert!(result.status.success() && result.stdout.starts_with(b"; ModuleID") && result.stderr.is_empty(),
            "{name}: contextual identifier failed: {}", String::from_utf8_lossy(&result.stderr));
    }
    // Field names and method names share a namespace, but distinct method
    // arities retain overload identity. Both source orders must reject.
    let overloads = compile(&compiler, &tmp.0,
        "define interface Probe as fnc x():int; fnc x(int a):int; end\npub fnc main():int{return 42;}\n");
    assert!(overloads.status.success() && overloads.stdout.starts_with(b"; ModuleID"),
        "different method arities must remain legal: {}", String::from_utf8_lossy(&overloads.stderr));
    let name_collisions = [
        ("field then method", "x:int; fnc x():int;"),
        ("method then field", "fnc x():int; x:int;"),
        ("overloads then field", "fnc x():int; fnc x(int a):int; x:int;"),
        ("duplicate field", "x:int; x:int;"),
        ("duplicate method slot", "fnc x():int; fnc x():bool;"),
    ];
    for (label, members) in name_collisions {
        let src = format!("define interface Probe as {members} end\npub fnc main():int{{return 42;}}\n");
        let rejected = compile(&compiler, &tmp.0, &src);
        assert_eq!(rejected.status.code(), Some(1), "{label}: expected compiler rejection");
        assert!(rejected.stdout.is_empty(), "{label}: emitted IR on rejection");
        assert!(String::from_utf8_lossy(&rejected.stderr).contains("TYPE_ONLY_DUPLICATE_MEMBER"),
            "{label}: wrong diagnostic: {}", String::from_utf8_lossy(&rejected.stderr));
    }

    let structural = compile(&compiler, &tmp.0, structural_positive());
    assert!(structural.status.success() &&
            structural.stdout.starts_with(b"; ModuleID"),
        "structural width subtype must emit LLVM IR: status={:?}, stderr={}",
        structural.status, String::from_utf8_lossy(&structural.stderr));
    let ir = String::from_utf8_lossy(&structural.stdout);
    assert!(ir.contains("structural.value"),
        "structural lowering must materialize explicit scalar projection loads");
    assert!(!ir.contains("structural.reflect") && !ir.contains("structural.cast"),
        "structural lowering must not use reflection or raw layout casts");

    let native_executed = clang.is_some();
    if let Some(clang) = clang.as_ref() {
        let clang = clang.canonicalize().expect("clang must exist");
        run_native(&clang, &tmp.0, &structural.stdout, 3);
    }

    // Structural parameter admission retains a shared source loan for the
    // entire ordered call, even if the backend materializes scalar snapshots.
    let shared = structural_positive()
        .replace("structural PointLike point):", "structural PointLike point, structural PointLike second):")
        .replace("point.x + point.y", "point.x + second.y")
        .replace("sum(point)", "sum(point, point)");
    let shared_output = compile(&compiler, &tmp.0, &shared);
    assert!(shared_output.status.success() && shared_output.stdout.starts_with(b"; ModuleID"),
        "two shared structural arguments should be legal: {}", String::from_utf8_lossy(&shared_output.stderr));

    let mixed_template = r#"define interface PointLike as
  x: int;
end
define class Point as
  pub let int x = 1;
end
fnc read(structural PointLike shape, borrow mut Point owner): int {
  return shape.x + owner.x;
}
pub fnc main(): int {
  let mut Point point = new Point();
  let mut Point other = new Point();
  return read(point, rt mut borrow other);
}
"#;
    let distinct = compile(&compiler, &tmp.0, mixed_template);
    assert!(distinct.status.success() && distinct.stdout.starts_with(b"; ModuleID"),
        "distinct owners must admit shared and exclusive arguments: {}", String::from_utf8_lossy(&distinct.stderr));
    for (label, source) in [
        ("shared before exclusive", mixed_template.replace("rt mut borrow other", "rt mut borrow point")),
        ("exclusive before shared", mixed_template
            .replace("read(structural PointLike shape, borrow mut Point owner)", "read(borrow mut Point owner, structural PointLike shape)")
            .replace("read(point, rt mut borrow other)", "read(rt mut borrow point, point)")),
    ] {
        let denied = compile(&compiler, &tmp.0, &source);
        assert!(!denied.status.success() && denied.stdout.iter().all(u8::is_ascii_whitespace),
            "{label}: overlapping loan emitted LLVM IR");
        let diagnostic = String::from_utf8_lossy(&denied.stderr);
        assert!(diagnostic.contains("conflicting active native borrow") ||
                diagnostic.contains("requires live readable source"),
            "{label}: unexpected diagnostic: {diagnostic}");
    }

    // A nested later argument must see the outer call's active shared
    // structural loan. The nested call may release only its own loans.
    let nested_template = r#"define interface PointLike as
  x: int;
end
define class Point as
  pub let int x = 1;
end
fnc read_exclusive(borrow mut Point owner): int {
  return owner.x;
}
fnc sum(structural PointLike shape, int value): int {
  return shape.x + value;
}
pub fnc main(): int {
  let mut Point point = new Point();
  let mut Point other = new Point();
  return sum(point, read_exclusive(rt mut borrow other));
}
"#;
    let distinct_nested = compile(&compiler, &tmp.0, nested_template);
    assert!(distinct_nested.status.success() && distinct_nested.stdout.starts_with(b"; ModuleID"),
        "nested exclusive argument on distinct owner must admit: {}", String::from_utf8_lossy(&distinct_nested.stderr));
    let overlap_nested = compile(&compiler, &tmp.0,
        &nested_template.replace("rt mut borrow other", "rt mut borrow point"));
    assert!(!overlap_nested.status.success() && overlap_nested.stdout.iter().all(u8::is_ascii_whitespace),
        "nested exclusive argument bypassed outer structural loan");
    assert!(String::from_utf8_lossy(&overlap_nested.stderr).contains("conflicting active native borrow"),
        "nested loan rejection must be ownership-specific: {}", String::from_utf8_lossy(&overlap_nested.stderr));

    let forwarded = r#"define type alias Count as int;
define interface Link as
  ok: bool;
  count: Count;
end
define class Impl as
  pub val int extra: 99;
  pub val int count: 5;
  pub val bool ok: true;
end
fnc get(structural Link shape, int offset): int {
  if (shape.ok) { return shape.count + offset; } fi
  return 0;
}
fnc forward(shape: structural Link): int {
  return get(offset: 2, shape: shape);
}
pub fnc main(): int {
  let Impl value = new Impl();
  return forward(value);
}
"#;
    let forwarded_output = compile(&compiler, &tmp.0, forwarded);
    assert!(forwarded_output.status.success(), "typed named structural forwarding failed: {}",
        String::from_utf8_lossy(&forwarded_output.stderr));
    if let Some(clang) = clang.as_ref() {
        let clang = clang.canonicalize().expect("clang must exist");
        run_native(&clang, &tmp.0, &shared_output.stdout, 3);
        run_native(&clang, &tmp.0, &distinct.stdout, 2);
        run_native(&clang, &tmp.0, &distinct_nested.stdout, 2);
        run_native(&clang, &tmp.0, &forwarded_output.stdout, 7);
    }

    let probes = [
        ("malformed legacy interface parameter",
            "define interface HasId\n id:int;\nend\nfnc take(structural HasId v):int{return v.id;}\n"),
        ("inline record parameter",
            "fnc take(structural { id:int } v):int{return v.id;}\n"),
        ("missing public field",
r#"define interface PointLike as
  x: int;
  y: int;
end
define class Point as
  pub val int x: 1;
end
fnc sum(structural PointLike point): int { return point.x + point.y; }
pub fnc main(): int { let Point point = new Point(); return sum(point); }
"#),
        ("private field cannot satisfy shape",
r#"define interface PointLike as
  x: int;
  y: int;
end
define class Point as
  pub val int x: 1;
  val int y: 2;
end
fnc sum(structural PointLike point): int { return point.x + point.y; }
pub fnc main(): int { let Point point = new Point(); return sum(point); }
"#),
        ("field type mismatch",
r#"define interface PointLike as
  x: int;
  y: int;
end
define class Point as
  pub val int x: 1;
  pub val bool y: true;
end
fnc sum(structural PointLike point): int { return point.x + point.y; }
pub fnc main(): int { let Point point = new Point(); return sum(point); }
"#),
        ("mutation through readonly structural view",
r#"define interface PointLike as
  x: int;
end
define class Point as
  pub let int x = 1;
end
fnc mutate(structural PointLike point): int {
  point.x = 2;
  return point.x;
}
pub fnc main(): int { let Point point = new Point(); return mutate(point); }
"#),
        ("explicit mutable structural borrow",
r#"define interface PointLike as
  x: int;
end
fnc mutate(borrow mut structural PointLike point): int { return point.x; }
"#),
        ("named shape pattern",
            "fnc main():int { match 1 over on structural HasId v -> { return 1; } on _ -> { return 0; } end }\n"),
        ("inline shape pattern",
            "fnc main():int { match 1 over on structural { id:int } v -> { return 1; } on _ -> { return 0; } end }\n"),
        ("tuple parameter",
            "fnc take(structural Tuple<int,string> v):int{return v[0];}\n"),
        ("tuple pattern",
            "fnc main():int { match 1 over on structural (int,int) v -> { return 1; } on _ -> { return 0; } end }\n"),
        ("actor parameter",
            "actor fnc take(structural { id:int } v):int{return 1;}\n"),
    ];
    for (name, src) in probes {
        let output = compile(&compiler, &tmp.0, src);
        assert!(!output.status.success(),
            "{name}: unsupported/invalid structural program compiled");
        assert!(output.stdout.iter().all(u8::is_ascii_whitespace),
            "{name}: emitted LLVM IR on rejection");
        let diagnostic = String::from_utf8_lossy(&output.stderr);
        assert!(!diagnostic.is_empty(), "{name}: missing diagnostic");
        if name == "missing public field" || name == "private field cannot satisfy shape" {
            assert!(diagnostic.contains("STRUCTURAL_MISSING_PUBLIC_FIELD"), "{name}: {diagnostic}");
        }
        if name == "field type mismatch" {
            assert!(diagnostic.contains("STRUCTURAL_FIELD_TYPE_MISMATCH"), "{name}: {diagnostic}");
        }
    }

    // Distinguish a compiler-owned unsupported-structural diagnostic from
    // accidental generic parser failure. These exact constructs must reject
    // after recognizing their intended syntactic position.
    let specific = [
        ("callable", "structural fnc main(): int { return 1; }\n", "native structural callable requires"),
        ("routine callable", "structural routine main(): int { return 1; }\n", "native structural callable requires"),
        ("parameter", "fnc check(structural Shape s): int { return 1; }\n", "STRUCTURAL_UNKNOWN_INTERFACE"),
        ("routine parameter", "routine check(structural Shape s): int { return 1; }\n", "STRUCTURAL_UNKNOWN_INTERFACE"),
        ("name-first parameter", "fnc check(s: structural Shape):int{return 1;}\n", "STRUCTURAL_UNKNOWN_INTERFACE"),
        ("name-first routine", "routine check(s: structural Shape):int{return 1;}\n", "STRUCTURAL_UNKNOWN_INTERFACE"),
        ("borrow parameter", "fnc check(borrow structural Shape s):int{return 1;}\n", "STRUCTURAL_MUTABILITY_UNSUPPORTED"),
        ("mutable borrow parameter", "fnc check(borrow mut structural Shape s):int{return 1;}\n", "STRUCTURAL_MUTABILITY_UNSUPPORTED"),
        ("name-first borrow parameter", "fnc check(s: borrow structural Shape):int{return 1;}\n", "STRUCTURAL_MUTABILITY_UNSUPPORTED"),
        ("attached bang borrow parameter", "fnc check(s: borrow! mut structural Shape):int{return 1;}\n", "STRUCTURAL_MUTABILITY_UNSUPPORTED"),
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
    println!(
        "PASS: scalar control; structural width subtype -> IR{}; {} negative no-IR/no-artifact checks",
        if native_executed { " -> five native O0/O2 exact returns (3,3,2,2,7)" } else { "" },
        probes.len());
}
