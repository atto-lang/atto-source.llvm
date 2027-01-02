//! Does a compiler give the results and diagnostics in
//! `contracts/v1/semantics/cases.json`? Programs are compiled and run.
//!
//! What a program means belongs to the suite, not to either compiler.

use crate::admission::{backend, cases, check_fixture, compare_inventory, count, has_pending, text};
use crate::args::{fill, template, Args};
use crate::schema::Schema;
use crate::{clip, hex, is_commit, process, read, read_json, write_report, Result, Workspace};
use regex::RegexBuilder;
use serde_json::{json, Value};
use sha2::{Digest, Sha256};
use std::collections::BTreeSet;
use std::path::Path;
use std::time::Duration;

fn pattern(backend: &str, class: &str) -> Option<&'static str> {
    Some(match (backend, class) {
        ("llvm", "unknown_name") => "unknown parameter",
        ("llvm", "call_arity") => "wrong call arity",
        ("llvm", "duplicate_declaration") =>
            r"(?:duplicate function|function '[^'\r\n]+' already has arity [0-9]+; parameter and return types do not select overloads)",
        ("llvm", "integer_overflow") => "overflows signed 64-bit",
        ("graal", "unknown_name") => "unknown name",
        ("graal", "call_arity") => "(arity|argument|expects)",
        ("graal", "duplicate_declaration") => "(duplicate|already has arity)",
        ("graal", "integer_overflow") => "(overflow|out of range)",
        (_, "unterminated_comment") => "unterminated block comment",
        (_, "ownership_violation") => "(borrow|ownership|mutat)",
        _ => return None,
    })
}

/// The suite and a digest of everything that defines it.
///
/// The digest covers the programs and schemas, not only the manifest, so two
/// backends cannot run different programs under the same suite identity. Names
/// and contents are length-prefixed to keep their boundaries unambiguous.
pub fn load_suite(root: &Path) -> Result<(Value, String)> {
    let suite = read_json(&root.join("cases.json"))?;
    Schema::load(&root.join("schema.json"))?.validate(&suite)?;
    let (mut ids, mut files) = (BTreeSet::new(), BTreeSet::new());
    for case in cases(&suite) {
        let id = text(case, "id");
        if !ids.insert(id) {
            return Err(format!("duplicate case: {id}"));
        }
        check_fixture(root, text(case, "source"))?;
        files.insert(text(case, "source").to_string());
        if has_pending(case) != case.get("pending_reason").is_some() {
            return Err(format!("a case needs a pending reason exactly when it is pending: {id}"));
        }
        if case["backends"].as_object().is_some_and(|all| all.values().all(|state| state == "pending")) {
            return Err(format!("a case cannot be pending on both backends: {id}"));
        }
    }
    compare_inventory(root, &files)?;
    let mut hash = Sha256::new_with_prefix(b"oreslang-conformance-suite-v1.1\0");
    let fixed = ["cases.json", "schema.json", "report.schema.json", "main.tsp"];
    for name in fixed.into_iter().chain(files.iter().map(String::as_str)) {
        let data = read(&root.join(name))?;
        hash.update((name.len() as u32).to_be_bytes());
        hash.update(name);
        hash.update((data.len() as u64).to_be_bytes());
        hash.update(data);
    }
    Ok((suite, hex(hash.finalize())))
}

/// A crash, a missing compiler or a setup failure is not a rejection, and a
/// rejection must name the error the case is about.
fn is_expected_rejection(code: i32, stdout: &str, stderr: &str, class: &str, backend: &str) -> bool {
    code == 1
        && !(backend == "llvm" && !stdout.trim().is_empty())
        && pattern(backend, class).is_some_and(|pattern| {
            RegexBuilder::new(pattern).case_insensitive(true).build().is_ok_and(|p| p.is_match(stderr))
        })
}

pub struct Tools<'a> {
    pub backend: &'a str,
    pub compiler: Vec<String>,
    pub clang: &'a str,
    /// Graal only: runs a program and exits with its result.
    pub runner: Option<Vec<String>>,
    pub limit: Duration,
}

/// Ok: the fields of a passing record. Err: what went wrong, and the observed
/// exit status if the program ran.
type Verdict = std::result::Result<Value, (String, Option<i32>)>;

fn check_program(argv: &[String], folder: &Path, expected: i64, limit: Duration) -> Verdict {
    let guest = process::run(argv, folder, b"", limit);
    let code = guest.finished().map_err(|e| (format!("toolchain/runtime failure: {e}"), None))?;
    if i64::from(code) == expected && guest.stdout.is_empty() && guest.stderr.is_empty() {
        return Ok(json!({"observed_exit": code}));
    }
    Err((format!("expected exit={expected}; actual={code}; stdout={:?}; stderr={:?}",
        clip(&guest.out(), 160), clip(&guest.err(), 160)), Some(code)))
}

/// Compiles textual LLVM IR to a program.
pub fn link(clang: &str, ir: &[u8], folder: &Path, limit: Duration) -> Result<String> {
    if !ir.starts_with(b"; ModuleID") {
        return Err("the compiler did not emit LLVM IR".into());
    }
    let program = folder.join("main").to_string_lossy().into_owned();
    let argv = [clang, "-x", "ir", "-", "-o", &program].map(String::from);
    let built = process::run(&argv, folder, ir, limit);
    match built.finished()? {
        0 => Ok(program),
        _ => Err(format!("Clang failed: {}", clip(&built.err(), 450))),
    }
}

fn check_case(root: &Path, case: &Value, tools: &Tools) -> Verdict {
    let broken = |error: String| (format!("toolchain/runtime failure: {error}"), None);
    let source = root.join(text(case, "source")).to_string_lossy().into_owned();
    let compiled = process::run(&fill(&tools.compiler, &source), Path::new("."), b"", tools.limit);
    let code = compiled.finished().map_err(broken)?;
    if case["kind"] == "diagnostic" {
        let class = text(case, "diagnostic_class");
        return if is_expected_rejection(code, &compiled.out(), &compiled.err(), class, tools.backend) {
            Ok(json!({"diagnostic_class": class}))
        } else {
            Err((format!("code={code}: {}", clip(&compiled.err(), 450)), None))
        };
    }
    if code != 0 {
        return Err((format!("compiler exit={code}: {}", clip(&compiled.err(), 450)), None));
    }
    let expected = case["expected_exit"].as_i64().unwrap_or(-1);
    if tools.backend == "graal" {
        let runner = tools.runner.as_ref().ok_or(("--run-command is not configured".to_string(), None))?;
        return check_program(&fill(runner, &source), Path::new("."), expected, tools.limit);
    }
    if tools.clang.is_empty() {
        return Err(("Clang is required for native results".into(), None));
    }
    let folder = Workspace::new("atto-conformance").map_err(broken)?;
    let program = link(tools.clang, &compiled.stdout, &folder.0, tools.limit).map_err(|e| (e, None))?;
    check_program(&[program], &folder.0, expected, tools.limit)
}

pub fn run_case(root: &Path, case: &Value, tools: &Tools) -> Value {
    let mut record = json!({"id": case["id"], "status": "pass"});
    match check_case(root, case, tools) {
        Ok(evidence) => {
            for (name, value) in evidence.as_object().into_iter().flatten() {
                record[name] = value.clone();
            }
            record["detail"] = "".into();
        }
        Err((detail, observed)) => {
            record["status"] = "fail".into();
            if let Some(code) = observed {
                record["observed_exit"] = code.into();
            } else if case["kind"] == "diagnostic" {
                record["diagnostic_class"] = "unclassified".into();
            }
            record["detail"] = clip(&detail, 700).into();
        }
    }
    record
}

pub fn main(root: &Path, raw: &[String]) -> Result<bool> {
    let valued = ["backend", "command", "clang", "run-command", "revision", "timeout", "report"];
    let args = Args::parse(raw, &valued, &["validate"])?;
    let (suite, digest) = load_suite(root)?;
    if args.has("validate") {
        if raw.len() != 1 {
            return Err("--validate takes no other option".into());
        }
        println!("Validated {} semantic cases, SHA256={digest}", cases(&suite).len());
        return Ok(true);
    }
    let revision = args.required("revision")?;
    if !is_commit(revision) {
        return Err("--revision must be a 40-character Git commit SHA".into());
    }
    let tools = Tools {
        backend: backend(&args)?,
        compiler: template(args.required("command")?)?,
        clang: args.get("clang").unwrap_or_default(),
        runner: args.get("run-command").map(template).transpose()?,
        limit: Duration::from_secs(args.number("timeout", 30, 1, 300)?),
    };
    if tools.runner.is_some() && tools.backend != "graal" {
        return Err("--run-command is only for the graal backend".into());
    }
    let mut results = Vec::new();
    for case in cases(&suite) {
        let result = if case["backends"][tools.backend] == "pending" {
            json!({"id": case["id"], "status": "pending", "detail": case["pending_reason"]})
        } else {
            run_case(root, case, &tools)
        };
        let status = text(&result, "status");
        let detail = if status == "fail" { format!(": {}", text(&result, "detail")) } else { String::new() };
        println!("{} {} ({}){detail}", status.to_uppercase(), text(case, "id"), tools.backend);
        results.push(result);
    }
    let (passed, pending, failed) = (count(&results, "pass"), count(&results, "pending"), count(&results, "fail"));
    if let Some(path) = args.get("report") {
        write_report(path, &json!({"schema_version": "1.1.0", "backend": tools.backend, "suite_sha256": digest,
            "source_revision": revision, "results": results}))?;
    }
    println!("SUMMARY pass={passed} pending={pending} fail={failed}; pending is NOT pass");
    Ok(failed == 0)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::process::sh;

    fn root() -> std::path::PathBuf {
        crate::repository().join("contracts/v1/semantics")
    }

    fn tools<'a>(backend: &'a str, compiler: &str, clang: &'a str, runner: Option<&str>) -> Tools<'a> {
        Tools { backend, compiler: sh(compiler), clang, runner: runner.map(sh), limit: Duration::from_secs(20) }
    }

    #[test]
    fn a_rejection_needs_status_one_and_the_right_diagnostic() {
        let check = |code, out, err, class| is_expected_rejection(code, out, err, class, "llvm");
        assert!(check(1, "", "Unknown parameter 'x'", "unknown_name"));
        for code in [0, 2, 3, 126, 127, -9, -11] {
            assert!(!check(code, "", "unknown parameter", "unknown_name"), "{code}");
        }
        assert!(!check(1, "", "wrong call arity", "unknown_name"));
        assert!(!check(1, "", "", "unknown_name"));
        assert!(!check(1, "partial IR", "unknown parameter", "unknown_name"));
        assert!(!check(1, "", "anything", "no_such_class"));
        assert!(check(1, "", "duplicate function", "duplicate_declaration"));
    }

    #[test]
    fn the_duplicate_arity_diagnostic_is_specific() {
        let message = "oreslang-llvmc: function 'f' already has arity 0; parameter and return types \
            do not select overloads at byte 27 [file: duplicate.ores]";
        let check = |code, out, err| is_expected_rejection(code, out, err, "duplicate_declaration", "llvm");
        assert!(check(1, "", message));
        for (code, out, err) in [
            (1, "", "wrong call arity"), (1, "", "function 'f' already has arity 0"),
            (1, "", "parameter and return types do not select overloads"),
            (1, "partial IR", message), (0, "", message), (2, "", message), (-11, "", message),
        ] {
            assert!(!check(code, out, err), "{code} {out} {err}");
        }
    }

    #[test]
    fn every_class_in_the_schema_has_a_pattern() {
        let schema = read_json(&root().join("schema.json")).unwrap();
        let classes = schema.pointer("/$defs/case/properties/diagnostic_class/enum").unwrap();
        for class in classes.as_array().unwrap() {
            for backend in ["llvm", "graal"] {
                assert!(pattern(backend, class.as_str().unwrap()).is_some(), "{backend} {class}");
            }
        }
    }

    #[test]
    fn a_changed_program_or_schema_changes_the_digest() {
        let (suite, original) = load_suite(&root()).unwrap();
        assert!(cases(&suite).len() >= 10 && original.len() == 64);
        let copy = Workspace::new("atto-suite").unwrap();
        std::fs::create_dir(copy.0.join("fixtures")).unwrap();
        for name in ["cases.json", "schema.json", "report.schema.json", "main.tsp"] {
            std::fs::copy(root().join(name), copy.0.join(name)).unwrap();
        }
        for name in crate::admission::fixtures_on_disk(&root()).unwrap() {
            std::fs::copy(root().join(&name), copy.0.join(&name)).unwrap();
        }
        assert_eq!(load_suite(&copy.0).unwrap().1, original);
        for name in [text(&cases(&suite)[0], "source"), "schema.json"] {
            let file = copy.0.join(name);
            let before = read(&file).unwrap();
            std::fs::write(&file, [&before[..], b"\n"].concat()).unwrap();
            assert_ne!(load_suite(&copy.0).unwrap().1, original, "{name}");
            std::fs::write(&file, before).unwrap();
        }
        std::fs::write(copy.0.join("fixtures/extra.ores"), "x").unwrap();
        assert!(load_suite(&copy.0).is_err());
    }

    #[test]
    fn a_compiler_crash_is_not_a_rejection() {
        let case = json!({"id": "diagnostic.crash", "kind": "diagnostic", "source": "fixtures/unknown.ores",
            "diagnostic_class": "unknown_name"});
        for (end, status) in [("exit 1", "pass"), ("exit 2", "fail"), ("exit 127", "fail"), ("kill -SEGV $$", "fail")] {
            let tools = tools("llvm", &format!("echo unknown parameter >&2; {end}"), "", None);
            assert_eq!(run_case(&root(), &case, &tools)["status"], status, "{end}");
        }
    }

    fn native() -> Value {
        json!({"id": "native.add", "kind": "native_exit", "source": "fixtures/add.ores", "expected_exit": 42})
    }

    #[test]
    fn a_graal_result_needs_a_real_run_and_the_exact_exit() {
        let run = |compiler, runner| run_case(&root(), &native(), &tools("graal", compiler, "", runner));
        let good = run("exit 0", Some("exit 42"));
        assert_eq!((&good["status"], &good["observed_exit"]), (&json!("pass"), &json!(42)));
        assert_eq!(run("exit 0", None)["status"], "fail");
        for wrong in ["exit 0", "exit 43", "echo unexpected; exit 42", "echo exception >&2; exit 42"] {
            assert_eq!(run("exit 0", Some(wrong))["status"], "fail", "{wrong}");
        }
        // A program that the compiler refuses is never run.
        let refused = run("exit 1", Some("exit 42"));
        assert_eq!(refused["status"], "fail");
        assert!(refused.get("observed_exit").is_none());
    }

    #[test]
    fn a_native_result_needs_ir_and_clang() {
        let ir = "echo \"; ModuleID = 'x'\"";
        for (compiler, clang) in [(ir, ""), (ir, "/definitely/missing"), (ir, "false"), ("echo no IR", "clang")] {
            assert_eq!(run_case(&root(), &native(), &tools("llvm", compiler, clang, None))["status"], "fail");
        }
    }
}
