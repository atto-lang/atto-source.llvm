//! Does a compiler accept and reject the programs in `contracts/v1/cases.json`?
//!
//! Nothing is executed: only the compiler's verdict counts. Pending cases are
//! listed and never counted as passed.

use crate::args::{fill, template, Args};
use crate::schema::Schema;
use crate::{clip, process, read_json, write_report, Result};
use serde_json::{json, Value};
use std::collections::BTreeSet;
use std::path::Path;
use std::time::Duration;

pub fn text<'a>(value: &'a Value, name: &str) -> &'a str {
    value[name].as_str().unwrap_or_default()
}

pub fn cases(suite: &Value) -> &[Value] {
    suite["cases"].as_array().map(Vec::as_slice).unwrap_or_default()
}

pub fn has_pending(case: &Value) -> bool {
    case["backends"].as_object().is_some_and(|all| all.values().any(|state| state == "pending"))
}

/// The `.ores` files in `root/fixtures`, as `fixtures/name`.
pub fn fixtures_on_disk(root: &Path) -> Result<BTreeSet<String>> {
    let folder = root.join("fixtures");
    let mut names = BTreeSet::new();
    for entry in std::fs::read_dir(&folder).map_err(|e| format!("{}: {e}", folder.display()))? {
        let name = entry.map_err(|e| e.to_string())?.file_name().to_string_lossy().into_owned();
        if name.ends_with(".ores") {
            names.insert(format!("fixtures/{name}"));
        }
    }
    Ok(names)
}

/// A fixture must be a non-empty regular file, not a link out of the folder.
pub fn check_fixture(root: &Path, name: &str) -> Result<()> {
    match std::fs::symlink_metadata(root.join(name)) {
        Ok(file) if file.is_file() && file.len() > 0 => Ok(()),
        _ => Err(format!("missing, empty or linked fixture: {name}")),
    }
}

pub fn compare_inventory(root: &Path, listed: &BTreeSet<String>) -> Result<()> {
    let found = fixtures_on_disk(root)?;
    let differing: Vec<_> = found.symmetric_difference(listed).collect();
    if differing.is_empty() { Ok(()) } else { Err(format!("unlisted or missing fixtures: {differing:?}")) }
}

pub fn load_suite(root: &Path) -> Result<Value> {
    let suite = read_json(&root.join("cases.json"))?;
    Schema::load(&root.join("schema/suite.schema.json"))?.validate(&suite)?;
    let (mut ids, mut files) = (BTreeSet::new(), BTreeSet::new());
    for case in cases(&suite) {
        let id = text(case, "id");
        if !ids.insert(id) {
            return Err(format!("duplicate case: {id}"));
        }
        check_fixture(root, text(case, "file"))?;
        files.insert(text(case, "file").to_string());
        if has_pending(case) != case.get("pending_reason").is_some() {
            return Err(format!("a case needs a pending reason exactly when it is pending: {id}"));
        }
    }
    compare_inventory(root, &files)?;
    Ok(suite)
}

/// Only the compiler's ordinary rejection status proves a rejection. Signals,
/// setup errors (2) and launcher failures (126, 127) never do.
fn verdict(case: &Value, backend: &str, code: i32, stdout: &str) -> bool {
    let wanted = if case["admission"] == "accept" { 0 } else { 1 };
    // A rejecting LLVM compiler must not leave partial IR on stdout.
    code == wanted && !(backend == "llvm" && code != 0 && !stdout.trim().is_empty())
}

pub fn run(root: &Path, suite: &Value, backend: &str, argv: &[String], limit: Duration) -> Vec<Value> {
    let mut results = Vec::new();
    for case in cases(suite) {
        let id = text(case, "id");
        if case["backends"][backend] == "pending" {
            println!("PENDING {backend}: {id}: {}", text(case, "pending_reason"));
            results.push(json!({"id": id, "status": "pending", "diagnostic": case["pending_reason"]}));
            continue;
        }
        let source = root.join(text(case, "file"));
        let outcome = process::run(&fill(argv, &source.to_string_lossy()), Path::new("."), b"", limit);
        let (passed, code, mut diagnostic) = match outcome.finished() {
            Ok(code) => {
                let (out, err) = (outcome.out(), outcome.err());
                (verdict(case, backend, code, &out), code, if err.is_empty() { out } else { err })
            }
            Err(error) => (false, -1, error),
        };
        diagnostic = clip(diagnostic.trim(), 700);
        let mut record = json!({"id": id, "status": if passed { "pass" } else { "fail" },
            "observed_exit_code": code, "elapsed_ms": outcome.milliseconds});
        if passed {
            println!("PASS {backend}: {id}");
        } else {
            println!("FAIL {backend}: {id} :: {diagnostic}");
            record["diagnostic"] = diagnostic.into();
        }
        results.push(record);
    }
    results
}

pub fn count(results: &[Value], status: &str) -> usize {
    results.iter().filter(|result| result["status"] == status).count()
}

pub fn backend(args: &Args) -> Result<&str> {
    match args.required("backend")? {
        name @ ("llvm" | "graal") => Ok(name),
        other => Err(format!("unknown backend {other}")),
    }
}

pub fn main(root: &Path, raw: &[String]) -> Result<bool> {
    let args = Args::parse(raw, &["backend", "command", "timeout", "report"], &["validate"])?;
    let suite = load_suite(root)?;
    println!("Validated {} conformance cases (schema {})", cases(&suite).len(), text(&suite, "schema_version"));
    if args.has("validate") {
        if raw.len() != 1 {
            return Err("--validate takes no other option".into());
        }
        return Ok(true);
    }
    let backend = backend(&args)?;
    let argv = template(args.required("command")?)?;
    let limit = Duration::from_secs(args.number("timeout", 90, 1, 300)?);
    let results = run(root, &suite, backend, &argv, limit);
    let (passed, pending, failed) = (count(&results, "pass"), count(&results, "pending"), count(&results, "fail"));
    if let Some(path) = args.get("report") {
        write_report(path, &json!({"schema_version": suite["schema_version"], "backend": backend, "results": results}))?;
    }
    println!("RESULT: {passed} required cases passed, {failed} failed, {pending} pending (NOT counted as pass)");
    Ok(failed == 0)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn probe(script: &str, admission: &str, backend: &str, state: &str) -> Value {
        let mut case = json!({"id": "probe.status", "file": "fixtures/probe.ores", "admission": admission,
            "backends": {}, "pending_reason": "test of pending handling"});
        case["backends"][backend] = state.into();
        let argv = ["sh", "-c", script, "{source}"].map(String::from);
        let limit = Duration::from_secs(20);
        run(Path::new("."), &json!({"cases": [case]}), backend, &argv, limit).remove(0)
    }

    #[test]
    fn only_the_rejection_status_is_a_rejection() {
        for backend in ["graal", "llvm"] {
            assert_eq!(probe("exit 1", "reject", backend, "required")["status"], "pass");
            for code in [0, 2, 126, 127, 137, 255] {
                let result = probe(&format!("exit {code}"), "reject", backend, "required");
                assert_eq!(result["status"], "fail", "{code}");
            }
            let killed = probe("kill -TERM $$", "reject", backend, "required");
            assert_eq!((&killed["status"], &killed["observed_exit_code"]), (&json!("fail"), &json!(-15)));
        }
    }

    #[test]
    fn acceptance_needs_success() {
        assert_eq!(probe("exit 0", "accept", "graal", "required")["status"], "pass");
        assert_eq!(probe("exit 1", "accept", "graal", "required")["status"], "fail");
    }

    #[test]
    fn a_rejection_must_not_leave_partial_ir() {
        assert_eq!(probe("echo partial IR; exit 1", "reject", "llvm", "required")["status"], "fail");
    }

    #[test]
    fn a_pending_case_is_not_run() {
        let result = probe("exit 99", "reject", "graal", "pending");
        assert_eq!(result["status"], "pending");
        assert!(result.get("observed_exit_code").is_none());
    }

    #[test]
    fn a_missing_compiler_fails() {
        let suite = json!({"cases": [{"id": "x", "file": "f", "admission": "reject", "backends": {"llvm": "required"}}]});
        let argv = ["/definitely/missing".into(), "{source}".into()];
        let results = run(Path::new("."), &suite, "llvm", &argv, Duration::from_secs(1));
        assert_eq!(results[0]["status"], "fail");
    }

    #[test]
    fn the_checked_in_suite_is_valid() {
        assert!(!cases(&load_suite(&crate::repository().join("contracts/v1")).unwrap()).is_empty());
    }
}
