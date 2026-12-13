//! Executable source-level gates for the collection storage contract.
//!
//! Covers the claims that can be observed from an AttoLang program compiled to
//! LLVM IR and linked with the trusted `Array<int>` region:
//!
//!   CS01  an empty owner admits no element buffer
//!   CS05  five appends are checked appends over one owner, not one allocation
//!         per element
//!   CS07  `clear()` resets live length and the next append stays on the
//!         single-buffer path
//!
//! The gate asserts the exact lowering counts in the compiler artifact and the
//! guest-visible result. Capacity retention itself is *not* guest-visible; it
//! is proven by `native_int_array_growth_contract` and
//! `native_freestanding_int_array_growth_contract`, which read the region
//! diagnostics. Exposing capacity to guests would be a language-surface change
//! and is deliberately out of scope here.
//!
//! Rust-only by policy: no interpreter, no Python source reference.

use std::{
    env, fs,
    path::{Path, PathBuf},
    process::{Command, ExitCode, Output},
    time::{SystemTime, UNIX_EPOCH},
};

/// A compiled-source case and the exact lowering counts it must produce.
struct Case {
    name: &'static str,
    source: &'static str,
    exit: i32,
    owner_creations: usize,
    clears: usize,
    appends: usize,
    reserves: usize,
}

/// CS01: an empty owner is one logical handle and no element buffer. The
/// artifact must contain exactly one region-owned creation and no append or
/// clear lowering.
const EMPTY_OWNER: Case = Case {
    name: "empty-owner",
    source: r#"pub fnc main(): int {
  let mut Array<int> values = new Array<int>();
  return values.size;
}
"#,
    exit: 0,
    owner_creations: 1,
    clears: 0,
    appends: 0,
    reserves: 0,
};

/// CS07a: four appends then `clear()` leaves length zero. The artifact must
/// reach the capacity-preserving clear ABI with a single owner creation; a
/// drop+new lowering would emit a second creation or no clear call.
const CLEAR_RESETS_LENGTH: Case = Case {
    name: "clear-resets-length",
    source: r#"pub fnc main(): int {
  let mut Array<int> values = new Array<int>();
  values.add(1);
  values.add(2);
  values.add(3);
  values.add(4);
  values.clear();
  return values.size;
}
"#,
    exit: 0,
    owner_creations: 1,
    clears: 1,
    appends: 4,
    reserves: 0,
};

/// CS07b: the append after `clear()` must remain inside the retained buffer.
/// `1 * 10 + 7 == 17`, with one creation, one clear and five appends. The exact
/// admission count is asserted by the runtime counter test; this gate proves
/// the language reaches the same single-buffer path.
const APPEND_AFTER_CLEAR: Case = Case {
    name: "append-after-clear",
    source: r#"pub fnc main(): int {
  let mut Array<int> values = new Array<int>();
  values.add(1);
  values.add(2);
  values.add(3);
  values.add(4);
  values.clear();
  values.add(7);
  return values.size * 10 + values.get(0);
}
"#,
    exit: 17,
    owner_creations: 1,
    clears: 1,
    appends: 5,
    reserves: 0,
};

/// CS05: five appends cross the first geometric boundary; the artifact keeps
/// appends as checked `try_add` calls, not one allocation per element.
const GEOMETRIC_GROWTH: Case = Case {
    name: "geometric-growth",
    source: r#"pub fnc main(): int {
  let mut Array<int> values = new Array<int>();
  values.add(1);
  values.add(2);
  values.add(3);
  values.add(4);
  values.add(5);
  return values.size;
}
"#,
    exit: 5,
    owner_creations: 1,
    clears: 0,
    appends: 5,
    reserves: 0,
};

/// CS18 shape: `reserve(8)` is one checked reservation, and the following
/// appends are checked appends that cannot grow. The gate pins the exact
/// lowering so a reserve that is silently dropped (or lowered as a
/// per-element admission) fails here; admission counts themselves are proven
/// by the runtime counter tests.
const RESERVE_THEN_APPEND: Case = Case {
    name: "reserve-then-append",
    source: r#"pub fnc main(): int {
  let mut Array<int> values = new Array<int>();
  values.reserve(8);
  values.add(1);
  values.add(2);
  values.add(3);
  values.add(4);
  return values.size * 10 + values.get(0);
}
"#,
    exit: 41,
    owner_creations: 1,
    clears: 0,
    appends: 4,
    reserves: 1,
};

const POSITIVE: &[Case] = &[
    EMPTY_OWNER,
    CLEAR_RESETS_LENGTH,
    APPEND_AFTER_CLEAR,
    GEOMETRIC_GROWTH,
    RESERVE_THEN_APPEND,
];

/// Effect arity is part of the contract: a malformed effect must be rejected
/// before any IR exists, not silently ignored by the runtime.
const NEGATIVE: &[(&str, &str, &str)] = &[
    (
        "clear-arity-reject",
        r#"pub fnc main(): int {
  let mut Array<int> values = new Array<int>();
  values.add(1);
  values.clear(1);
  return values.size;
}
"#,
        "clear",
    ),
    (
        "reserve-arity-reject",
        r#"pub fnc main(): int {
  let mut Array<int> values = new Array<int>();
  values.reserve();
  return values.size;
}
"#,
        "reserve",
    ),
];

struct Scratch(PathBuf);

impl Scratch {
    fn new() -> Result<Self, String> {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map_err(|err| format!("clock before Unix epoch: {err}"))?
            .as_nanos();
        let path = env::temp_dir().join(format!(
            "oreslang-clear-source-{}-{nanos}",
            std::process::id()
        ));
        fs::create_dir(&path)
            .map_err(|err| format!("create scratch {}: {err}", path.display()))?;
        Ok(Self(path))
    }

    fn path(&self) -> &Path {
        &self.0
    }
}

impl Drop for Scratch {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

fn run(argv: &[String]) -> Result<Output, String> {
    Command::new(&argv[0])
        .args(&argv[1..])
        .output()
        .map_err(|err| format!("spawn {:?}: {err}", argv))
}

fn require_file(path: &Path, role: &str) -> Result<(), String> {
    if path.is_file() {
        Ok(())
    } else {
        Err(format!("missing {role}: {}", path.display()))
    }
}

fn count(haystack: &str, needle: &str) -> usize {
    haystack.matches(needle).count()
}

fn verify(compiler: &Path, clang: &Path, root: &Path) -> Result<(), String> {
    let runtime = root.join("src/main/cpp/oreslang/runtime/NativeIntArrayRegion.c");
    let include = root.join("src/main/cpp");
    require_file(compiler, "compiler")?;
    require_file(clang, "clang")?;
    require_file(&runtime, "trusted Array<int> runtime")?;

    let scratch = Scratch::new()?;
    let work = scratch.path();

    for case in POSITIVE {
        let source_path = work.join(format!("{}.atto", case.name));
        fs::write(&source_path, case.source)
            .map_err(|err| format!("{}: write source: {err}", case.name))?;
        let compiler_argv = vec![
            compiler.display().to_string(),
            source_path.display().to_string(),
        ];
        let compiled = run(&compiler_argv)?;
        if !compiled.status.success() || !compiled.stderr.is_empty() {
            return Err(format!(
                "{}: compiler {:?}: {}",
                case.name,
                compiled.status.code(),
                String::from_utf8_lossy(&compiled.stderr)
            ));
        }
        let ir = String::from_utf8(compiled.stdout)
            .map_err(|err| format!("{}: IR is not UTF-8: {err}", case.name))?;
        for required in [
            "; ModuleID",
            "define i32 @main()",
            "@oreslang_int_array_try_region_open",
            "@oreslang_int_array_try_new",
        ] {
            if !ir.contains(required) {
                return Err(format!(
                    "{}: compiler did not emit {required:?}",
                    case.name
                ));
            }
        }
        if count(&ir, "call i32 @oreslang_int_array_try_new(") != case.owner_creations {
            return Err(format!(
                "{}: expected {} owned array creations, IR has {}",
                case.name,
                case.owner_creations,
                count(&ir, "call i32 @oreslang_int_array_try_new(")
            ));
        }
        if count(&ir, "call void @oreslang_int_array_clear(") != case.clears {
            return Err(format!(
                "{}: expected {} clear() lowerings, IR has {}",
                case.name,
                case.clears,
                count(&ir, "call void @oreslang_int_array_clear(")
            ));
        }
        if count(&ir, "call i32 @oreslang_int_array_try_add(") != case.appends {
            return Err(format!(
                "{}: expected {} checked append lowerings, IR has {}",
                case.name,
                case.appends,
                count(&ir, "call i32 @oreslang_int_array_try_add(")
            ));
        }
        if count(&ir, "call i32 @oreslang_int_array_try_reserve(") != case.reserves {
            return Err(format!(
                "{}: expected {} checked reserve lowerings, IR has {}",
                case.name,
                case.reserves,
                count(&ir, "call i32 @oreslang_int_array_try_reserve(")
            ));
        }
        for legacy in [
            "call i64 @oreslang_int_array_new(",
            "call void @oreslang_int_array_add(",
        ] {
            if ir.contains(legacy) {
                return Err(format!(
                    "{}: legacy aborting allocator remains in generated IR ({legacy})",
                    case.name
                ));
            }
        }
        // clear() must never be lowered as drop+new: a second region creation,
        // staged prepare or transfer would re-admit storage.
        for staging in [
            "call i32 @oreslang_int_array_try_transfer_many(",
            "call i32 @oreslang_int_array_try_prepare",
        ] {
            if ir.contains(staging) {
                return Err(format!(
                    "{}: clear path admitted staging storage ({staging})",
                    case.name
                ));
            }
        }

        let ll = work.join(format!("{}.ll", case.name));
        fs::write(&ll, ir.as_bytes())
            .map_err(|err| format!("{}: write IR: {err}", case.name))?;
        let exe = work.join(case.name);
        let link = vec![
            clang.display().to_string(),
            "-O1".to_string(),
            "-Wno-override-module".to_string(),
            "-std=c11".to_string(),
            "-x".to_string(),
            "ir".to_string(),
            ll.display().to_string(),
            "-x".to_string(),
            "c".to_string(),
            runtime.display().to_string(),
            "-I".to_string(),
            include.display().to_string(),
            "-o".to_string(),
            exe.display().to_string(),
        ];
        let linked = run(&link)?;
        if !linked.status.success() {
            return Err(format!(
                "{}: link {:?}: {}",
                case.name,
                linked.status.code(),
                String::from_utf8_lossy(&linked.stderr)
            ));
        }
        let executed = run(&[exe.display().to_string()])?;
        if executed.status.code() != Some(case.exit)
            || !executed.stdout.is_empty()
            || !executed.stderr.is_empty()
        {
            return Err(format!(
                "{}: native exit={:?}, expected={}, stdout={:?}, stderr={:?}",
                case.name,
                executed.status.code(),
                case.exit,
                String::from_utf8_lossy(&executed.stdout),
                String::from_utf8_lossy(&executed.stderr)
            ));
        }
    }

    for (name, source, diagnostic) in NEGATIVE {
        let source_path = work.join(format!("{name}.atto"));
        fs::write(&source_path, source)
            .map_err(|err| format!("{name}: write source: {err}"))?;
        let compiled = run(&[
            compiler.display().to_string(),
            source_path.display().to_string(),
        ])?;
        if compiled.status.success() {
            return Err(format!("{name}: was admitted but must be rejected"));
        }
        if !compiled.stdout.is_empty() {
            return Err(format!("{name}: rejection emitted IR"));
        }
        let stderr = String::from_utf8_lossy(&compiled.stderr);
        if !stderr.contains(diagnostic) {
            return Err(format!(
                "{name}: rejection did not name the {diagnostic}() rule: {stderr:?}"
            ));
        }
    }

    Ok(())
}

fn main() -> ExitCode {
    let args: Vec<String> = env::args().skip(1).collect();
    if args.len() != 3 {
        eprintln!("usage: <compiler> <clang> <source-root>");
        return ExitCode::from(2);
    }
    let compiler = PathBuf::from(&args[0]);
    let clang = PathBuf::from(&args[1]);
    let root = PathBuf::from(&args[2]);
    match verify(&compiler, &clang, &root) {
        Ok(()) => {
            println!("collection storage source gates passed");
            ExitCode::SUCCESS
        }
        Err(error) => {
            eprintln!("FAIL: {error}");
            ExitCode::FAILURE
        }
    }
}
