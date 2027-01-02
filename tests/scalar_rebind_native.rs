//! `rebind` scalar parameters, `let` shadowing and whole-subject match aliases,
//! from Atto source through the CLI to executed native guests.
use std::{fs, path::{Path, PathBuf}, process::Command};

struct Dir(PathBuf);
impl Drop for Dir { fn drop(&mut self) { let _ = fs::remove_dir_all(&self.0); } }
fn dir(tag: &str) -> Dir {
    let path = std::env::temp_dir().join(format!("atto-rebind-{tag}-{}", std::process::id()));
    fs::create_dir(&path).unwrap();
    Dir(path)
}
fn emit(dir: &Path, name: &str, source: &str) -> Result<PathBuf, String> {
    let input = dir.join(format!("{name}.atto"));
    let ir = dir.join(format!("{name}.ll"));
    fs::write(&input, source).unwrap();
    let out = Command::new(env!("CARGO_BIN_EXE_atto-llvm"))
        .arg(&input).arg("-o").arg(&ir).arg("--emit-llvm").output().unwrap();
    if out.status.success() { return Ok(ir); }
    assert!(!ir.exists(), "{name}: a rejected program left an artifact");
    Err(String::from_utf8_lossy(&out.stderr).into_owned())
}
fn runs(dir: &Path, name: &str, source: &str, expected: i32) {
    let ir = emit(dir, name, source).unwrap_or_else(|e| panic!("{name}: {e}"));
    for opt in ["-O0", "-O2"] {
        let exe = dir.join(format!("{name}{opt}"));
        let built = Command::new("clang").args(["-Wno-override-module", opt, "-x", "ir"])
            .arg(&ir).arg("-o").arg(&exe).output().unwrap();
        assert!(built.status.success(), "{name}: {}", String::from_utf8_lossy(&built.stderr));
        assert_eq!(Command::new(&exe).status().unwrap().code(), Some(expected), "{name} {opt}");
    }
}
fn rejects(dir: &Path, name: &str, source: &str, code: &str) {
    let error = emit(dir, name, source).expect_err(name);
    assert!(error.contains(code), "{name}: {error}");
}

#[test]
fn shared_incoming_scalar_binding_fixtures() {
    let dir = dir("shared");
    macro_rules! fixture { ($n:literal) => {
        ($n, include_str!(concat!("../contracts/incoming-scalar-bindings-v1/", $n, ".atto")))
    } }
    for ((name, source), code) in [(fixture!("incoming-alias-typed"), 42),
        (fixture!("incoming-alias-rebind"), 42), (fixture!("scalar-name-first"), 23)] {
        runs(&dir.0, name, source, code);
    }
    for ((name, source), code) in [(fixture!("incoming-alias-fixed-reject"), "E_IMMUTABLE"),
        (fixture!("incoming-alias-type-reject"), "E_TYPE"),
        (fixture!("incoming-alias-duplicate-reject"), "E_SYNTAX")] {
        rejects(&dir.0, name, source, code);
    }
}

#[test]
fn rebind_parameters_are_callee_local() {
    let dir = dir("params");
    let main = "pub fnc main(): int { val int n = 20; return bump(n) + n; }";
    runs(&dir.0, "rebound", &format!("fnc bump(rebind int n): int {{ set n <- n + 2; return n; }} {main}"), 42);
    runs(&dir.0, "nested", "fnc bump(rebind n: int): int { if n eq 41 then set n <- 42; fi return n; } pub fnc main(): int { return bump(41); }", 42);
    runs(&dir.0, "contextual", "fnc id(int rebind): int { return rebind; } fnc two(rebind: int, b: int): int { return rebind + b; } pub fnc main(): int { return two(id(40), 2); }", 42);
    // An unused marker changes nothing in the emitted code.
    let fixed = emit(&dir.0, "fixed", "fnc id(int n): int { return n; } pub fnc main(): int { return id(42); }").unwrap();
    let marked = emit(&dir.0, "marked", "fnc id(rebind int n): int { return n; } pub fnc main(): int { return id(42); }").unwrap();
    assert_eq!(fs::read(fixed).unwrap(), fs::read(marked).unwrap());
    for (name, formal, code) in [("bare", "int n", "E_IMMUTABLE"), ("twice", "rebind rebind int n", "E_SYNTAX"),
        ("referent", "rebind mut int n", "E_UNSUPPORTED"), ("both", "rebind int mut n", "E_UNSUPPORTED"),
        ("text", "rebind string n", "E_UNSUPPORTED")] {
        rejects(&dir.0, name, &format!("fnc bump({formal}): int {{ set n <- n + 2; return n; }} {main}"), code);
    }
}

#[test]
fn let_shadow_and_match_aliases() {
    let dir = dir("alias");
    for (name, source, code) in [
        ("shadow", "pub fnc main(): int { let x = 40; let x = x + 1; set x <- x + 1; return x; }", 42),
        ("const", "pub fnc main(): int { return match 42 over on _ as const z -> z end; }", 42),
        ("guard", "pub fnc main(): int { return match 42 over on 42 as rebind z when z == 42 -> { set z <- z + 1; return z; } on _ -> 0 end; }", 43),
        // A guard runs only after its pattern matches: this one would overflow.
        ("lazy", "pub fnc main(): int { return match 42 over on 41 as z when (z + 9223372036854775807) == 0 -> 0, on _ as const z -> z end; }", 42),
    ] { runs(&dir.0, name, source, code); }
    for (name, source, code) in [
        ("fixed-shadow", "pub fnc main(): int { val x = 40; let x = x + 1; return x; }", "E_DUPLICATE"),
        ("mut", "pub fnc main(): int { return match 42 over on _ as mut z -> 0 end; }", "E_UNSUPPORTED"),
        ("scope", "pub fnc main(): int { do match 42 over on _ as rebind z -> {} end return z; }", "E_UNBOUND"),
        ("guard-write", "pub fnc main(): int { do match 42 over on _ as val z when z == 42 -> { set z <- 1; } on _ -> {} end return 0; }", "E_IMMUTABLE"),
    ] { rejects(&dir.0, name, source, code); }
}
