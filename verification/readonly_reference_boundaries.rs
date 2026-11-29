// Exact shared readonly guest boundary runner, using only Rust std.
// Port of the prior 16-case matrix; no change to guest admission.
use std::{env, fs, path::{Path, PathBuf}, process::{Command, Output}, time::{SystemTime, UNIX_EPOCH}};

const SOURCE: &str = "// atto-ownership: borrow-default-v1\ndefine class Parcel as pub let int padding = 99; pub let int value = 21; end\nfnc get(Parcel p): int { return p.value; }\nfnc forward(Parcel p): int { return get(p); }\npub fnc main(): int { let p = new Parcel(); return forward(p) + get(p); }\n";
fn shape(n: usize) -> String {
    let fields = (0..n).map(|i| format!("pub let int f{i} = 6;")).collect::<Vec<_>>().join(" ");
    let helpers = (1..8).map(|i| format!("fnc h{i}(Parcel p): int {{ return h{}(p); }}", i-1)).collect::<Vec<_>>().join(" ");
    let calls = [0,1,2,3,4,5,7].iter().map(|i| format!("h{i}(p)")).collect::<Vec<_>>().join(" + ");
    format!("// atto-ownership: borrow-default-v1\ndefine class Parcel as {fields} end\nfnc h0(Parcel p): int {{ return p.f0; }} {helpers}\npub fnc main(): int {{ let p = new Parcel(); return {calls}; }}\n")
}
fn cases() -> Vec<(&'static str, String, bool)> {
    let s = SOURCE;
    vec![
        ("ordinary", s.into(), true),
        ("maximum-fields-helpers", shape(8), true),
        ("maximum-calls", shape(8).replace("return h0(p) +", "return h0(p) - h0(p) +").replace("f0 = 6", "f0 = 7"), true),
        ("last-field", shape(8).replace("p.f0", "p.f7"), true),
        ("ordered-subtraction", s.replace("padding = 99", "padding = 63").replace("return forward(p) + get(p);", "return forward(p) - get(p);").replace("return get(p);", "return p.padding;"), true),
        ("nineteen-digits", s.replace("value = 21", "value = 0000000000000000021"), true),
        ("twenty-digits", s.replace("value = 21", "value = 00000000000000000021"), false),
        ("nine-fields", shape(9), false),
        ("nine-helpers", shape(8).replace("pub fnc main", "fnc h8(Parcel p): int { return h7(p); } pub fnc main"), false),
        ("nine-calls", shape(8).replace("return h0(p) +", "return h0(p) + h0(p) + h0(p) +"), false),
        ("del-comment", format!("{s}//\u{7f}\n"), false),
        ("unicode-comment", format!("{s}// é\n"), false),
        ("overflow-literal", s.replace("value = 21", "value = 9223372036854775808"), false),
        ("mutation", s.replace("return p.value;", "p.value = 1; return p.value;"), false),
        ("missing-field", s.replace("p.value", "p.unknown"), false),
        ("recursive", s.replace("return get(p);", "return forward(p);"), false),
    ]
}
struct Scratch(PathBuf);
impl Drop for Scratch { fn drop(&mut self) { let _ = fs::remove_dir_all(&self.0); } }
fn checked(out: Output, context: &str) {
    assert!(out.status.success(), "{context}: {}", String::from_utf8_lossy(&out.stderr));
}
// Require a compiler diagnostic, not a crash, missing executable or wrapper failure.
fn clean_rejection(code: Option<i32>, stdout: &[u8], stderr: &[u8], backend: &str) -> bool {
    if !code.is_some_and(|c| (1..126).contains(&c)) || !stdout.is_empty() ||
       stderr.is_empty() || stderr.len() > 65536 { return false; }
    let Ok(message) = std::str::from_utf8(stderr) else { return false; };
    let lower = message.to_ascii_lowercase();
    if lower.trim().is_empty() || ["segmentation fault", "internal compiler error", "stack overflow",
        "panicked at", "traceback", "assertion failed", "core dumped"].iter().any(|s| lower.contains(s)) {
        return false;
    }
    // Exact JS rejection category is known; native diagnostics retain their
    // existing clean-rejection profile until separately qualified.
    backend != "js" || message.contains("E_NATIVE_READONLY:")
}
// Rejection must leave no directory entry, even an empty file.
fn artifact_absent(path: &Path) -> std::io::Result<bool> {
    match fs::symlink_metadata(path) {
        Ok(_) => Ok(false),
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => Ok(true),
        Err(e) => Err(e),
    }
}
fn run(backend: &str, compiler: &Path, dir: &Path) {
    for (name, source, accepted) in cases() {
        let input = dir.join(format!("{name}.atto"));
        fs::write(&input, source).expect("write source");
        let (mut command, out) = match backend {
            "js" => {
                let out = dir.join(format!("{name}.mjs"));
                let mut cmd = Command::new("node");
                cmd.arg(compiler).arg("--readonly-reference-v1").arg(&input).arg(format!("--out={}",out.display()));
                (cmd, out)
            }
            "forge" => {
                let mut cmd = Command::new(compiler);
                cmd.args(["emit-readonly-asm","x86_64"]).arg(&input);
                (cmd, dir.join(format!("{name}.s")))
            }
            "cranelift" => {
                let mut cmd = Command::new(compiler);
                cmd.arg("emit-object").arg(&input);
                (cmd, dir.join(format!("{name}.o")))
            }
            _ => panic!("unsupported backend"),
        };
        let result = command.output().expect("execute compiler");
        if !accepted {
            assert!(clean_rejection(result.status.code(), &result.stdout, &result.stderr, backend), "{name}: expected ordinary compiler rejection, got {:?}: {}", result.status.code(), String::from_utf8_lossy(&result.stderr));
            assert!(artifact_absent(&out).expect("inspect rejected output"),
                "{name}: rejected source published an output entry");
        } else {
            assert!(result.status.success(), "{name}: {}", String::from_utf8_lossy(&result.stderr));
            if backend == "js" {
                checked(Command::new("node").args(["--input-type=module", "-e", "const m=await import(process.argv[1]);if(m.main()!==42n)process.exit(1)"]).arg(&out).output().expect("execute ESM"), name);
            } else {
                assert!(!result.stdout.is_empty(), "{name}: successful native compiler emitted no artifact");
                fs::write(&out, result.stdout).expect("write native artifact");
                let host = dir.join("host.c");
                let source = if backend == "forge" {
                    "#include <stdint.h>\nextern int64_t oresforge_entry(void);int main(void){return oresforge_entry()!=42;}\n"
                } else {
                    "#include <stdint.h>\nextern int32_t oreslang_scalar_entry(int64_t,int64_t,int64_t,int64_t,int64_t*);int main(void){int64_t o=0;return oreslang_scalar_entry(0,0,0,0,&o)!=0||o!=42;}\n"
                };
                fs::write(&host, source).expect("write native harness");
                let exe = dir.join("guest");
                checked(Command::new("clang").arg(&out).arg(&host).arg("-o").arg(&exe).output().expect("link guest"), name);
                checked(Command::new(&exe).output().expect("run guest"), name);
            }
        }
        println!("{backend}|{name}|{}", if accepted {"GUEST_PASS"} else {"EXPECTED_REJECT"});
    }
}
// LLVM's typed readonly profile has a different resource envelope.
// Report six profile-specific boundaries without treating them as language-wide
// denials. Semantic errors must still be rejected without publication.
fn llvm_profile_boundary(name: &str) -> bool {
    matches!(name, "twenty-digits" | "nine-fields" | "nine-helpers" |
        "nine-calls" | "del-comment" | "unicode-comment")
}
// Linux CI only: observe direct calls to five wrapped allocator symbols.
// Object renaming keeps the actual emitted guest body intact.
fn measure_llvm_allocations(out: &Path, dir: &Path, opt: &str, expected: i32, name: &str) {
    let host = dir.join("allocation-harness.c");
    fs::write(&host, include_str!("readonly_allocation_harness.c")).expect("write allocation harness");
    let object = dir.join("allocation-guest.o");
    let exe = dir.join("allocation-guest");
    checked(Command::new("clang").args(["-x","ir",opt,"-c"]).arg(out).arg("-o").arg(&object)
        .output().expect("compile measured guest"), name);
    checked(Command::new("objcopy").arg("--redefine-sym").arg("main=atto_readonly_guest").arg(&object)
        .output().expect("rename guest entry"), name);
    let wrap = "-Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=aligned_alloc,--wrap=free";
    checked(Command::new("clang").args(["-std=c11","-Wall","-Wextra","-Werror",opt,"-fno-builtin"])
        .arg(&host).arg(&object).arg(wrap).arg("-o").arg(&exe).output().expect("link measured guest"), name);
    let result = Command::new(&exe).arg(expected.to_string()).output().expect("measure guest");
    assert!(result.status.success(), "{name} {opt}: allocation measurement failed: {}", String::from_utf8_lossy(&result.stdout));
    let receipt = format!("READONLY_ALLOC calls=100000 checksum={} alloc=0 free=0\n", 100000 * expected);
    assert_eq!(result.stdout, receipt.as_bytes(), "{name}: unexpected measurement receipt");
    assert!(result.stderr.is_empty(), "{name}: measurement stderr");
    print!("llvm|{name}|{opt}|{receipt}");
}
fn check_allocation_control(dir: &Path) {
    let host = dir.join("allocation-harness.c");
    fs::write(&host, include_str!("readonly_allocation_harness.c")).expect("write allocation harness");
    let control = dir.join("allocation-control.c");
    fs::write(&control, "#include <stdlib.h>\nint atto_readonly_guest(void){void*p=malloc(8);if(!p)abort();free(p);return 42;}\n").expect("write control");
    let exe = dir.join("allocation-control");
    for opt in ["-O0","-O2"] {
        checked(Command::new("clang").args(["-std=c11","-Wall","-Wextra","-Werror",opt,"-fno-builtin"])
            .arg(&host).arg(&control).arg("-Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=aligned_alloc,--wrap=free")
            .arg("-o").arg(&exe).output().expect("link allocation control"), "allocation control");
        let result = Command::new(&exe).arg("42").output().expect("run allocation control");
        assert_eq!(result.status.code(), Some(3));
        assert_eq!(result.stdout, b"READONLY_ALLOC calls=100000 checksum=4200000 alloc=100000 free=100000\n");
        assert!(result.stderr.is_empty());
        println!("llvm|allocation-control|{opt}|EXPECTED_ALLOCATION");
    }
}
fn run_llvm(compiler: &Path, dir: &Path) {
    check_allocation_control(dir);
    for (name, source, accepted) in cases() {
        let input = dir.join(format!("{name}.atto"));
        let out = dir.join(format!("{name}.ll"));
        fs::write(&input, source).expect("write source");
        let result = Command::new(compiler).arg(&input).arg("-o").arg(&out)
            .arg("--emit-llvm").output().expect("execute LLVM compiler");
        let boundary = llvm_profile_boundary(name);
        if !result.status.success() {
            assert!(!accepted, "{name}: expected positive guest: {}", String::from_utf8_lossy(&result.stderr));
            assert!(clean_rejection(result.status.code(), &result.stdout, &result.stderr, "llvm"),
                "{name}: not an ordinary compiler rejection: {}", String::from_utf8_lossy(&result.stderr));
            assert!(artifact_absent(&out).expect("inspect rejected artifact"), "{name}: rejected artifact exists");
            println!("llvm|{name}|{}", if boundary {"PROFILE_REJECT"} else {"EXPECTED_REJECT"});
            continue;
        }
        assert!(accepted || boundary, "{name}: semantic negative was admitted");
        let metadata = fs::symlink_metadata(&out).expect("emitted LLVM IR");
        assert!(metadata.is_file() && metadata.len() > 0, "{name}: missing regular IR");
        let expected = if name == "nine-calls" {54} else {42};
        for opt in ["-O0", "-O2"] {
            let exe = dir.join(format!("{name}{opt}"));
            checked(Command::new("clang").args(["-x", "ir", opt]).arg(&out)
                .arg("-o").arg(&exe).output().expect("link LLVM guest"), name);
            let guest = Command::new(&exe).output().expect("execute LLVM guest");
            assert_eq!(guest.status.code(), Some(expected), "{name} {opt}: incorrect exit");
            assert!(guest.stdout.is_empty() && guest.stderr.is_empty(), "{name}: unexpected guest output");
            println!("llvm|{name}|{opt}|{}", if boundary {"PROFILE_ACCEPT"} else {"GUEST_PASS"});
            measure_llvm_allocations(&out, dir, opt, expected, name);
        }
    }
}
fn main() {
    let args: Vec<_> = env::args_os().collect();
    assert_eq!(args.len(), 3, "usage: runner js|forge|cranelift|llvm compiler");
    let backend = args[1].to_str().expect("backend UTF-8");
    assert!(matches!(backend, "js" | "forge" | "cranelift" | "llvm"));
    let compiler = fs::canonicalize(&args[2]).expect("compiler");
    let nonce = SystemTime::now().duration_since(UNIX_EPOCH).expect("clock").as_nanos();
    let dir = env::temp_dir().join(format!("atto-readonly-{}-{nonce}", std::process::id()));
    // Exclusive creation: never overwrite or adopt an existing scratch directory.
    fs::create_dir(&dir).expect("exclusive scratch directory");
    let scratch = Scratch(dir);
    if backend == "llvm" { run_llvm(&compiler, &scratch.0); }
    else { run(backend, &compiler, &scratch.0); }
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn rejection_oracle_denies_crashes_and_unrelated_js_diagnostics() {
        let expected = b"error: E_NATIVE_READONLY: unsupported closed class reference profile";
        assert!(clean_rejection(Some(1), b"", expected, "js"));
        for status in [None, Some(0), Some(126), Some(127), Some(139), Some(255)] {
            assert!(!clean_rejection(status, b"", expected, "js"));
        }
        for message in [b"".as_slice(), b"   ", b"cannot find module", b"E_NATIVE_READONLY: segmentation fault", b"E_NATIVE_READONLY: internal compiler error"] {
            assert!(!clean_rejection(Some(1), b"", message, "js"));
        }
        assert!(!clean_rejection(Some(1), b"partial artifact", expected, "js"));
        assert!(clean_rejection(Some(1), b"", b"unsupported readonly source", "forge"));
    }
    #[test]
    fn rejected_artifact_contract_distinguishes_absence_from_empty_output() {
        let nonce = SystemTime::now().duration_since(UNIX_EPOCH).expect("clock").as_nanos();
        let dir = env::temp_dir().join(format!("atto-readonly-oracle-{}-{nonce}", std::process::id()));
        fs::create_dir(&dir).expect("exclusive scratch directory");
        let scratch = Scratch(dir);
        let out = scratch.0.join("output");
        assert!(artifact_absent(&out).unwrap());
        fs::write(&out, []).unwrap();
        assert!(!artifact_absent(&out).unwrap());
        fs::write(&out, b"artifact").unwrap();
        assert!(!artifact_absent(&out).unwrap());
        fs::remove_file(&out).unwrap();
        fs::create_dir(&out).unwrap();
        assert!(!artifact_absent(&out).unwrap());
        fs::remove_dir(&out).unwrap();
        assert!(artifact_absent(&out).unwrap());
    }
    #[test]
    fn llvm_boundary_partition_is_explicit() {
        let all = cases();
        assert_eq!(all.iter().filter(|x| llvm_profile_boundary(x.0)).count(), 6);
        assert!(all.iter().filter(|x| llvm_profile_boundary(x.0)).all(|x| !x.2));
        assert_eq!(all.iter().filter(|x| !x.2 && !llvm_profile_boundary(x.0)).count(), 4);
    }
    #[test]
    fn exact_closed_matrix() {
        let c = cases();
        assert_eq!(c.len(), 16);
        assert_eq!(c.iter().filter(|x| x.2).count(), 6);
        assert_eq!(c.iter().map(|x| x.0).collect::<std::collections::BTreeSet<_>>().len(), 16);
        assert!(c.iter().find(|x| x.0 == "del-comment").unwrap().1.contains('\u{7f}'));
        assert!(c.iter().find(|x| x.0 == "unicode-comment").unwrap().1.contains('é'));
    }
}
