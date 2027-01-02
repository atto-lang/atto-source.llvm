//! Compares the `semantics` reports of two backends.

use crate::admission::{cases, text};
use crate::args::Args;
use crate::schema::Schema;
use crate::{is_commit, read_json, semantics, Result};
use serde_json::Value;
use std::collections::BTreeMap;
use std::path::Path;

const BACKENDS: [&str; 2] = ["llvm", "graal"];

#[derive(Debug, PartialEq)]
struct Summary {
    /// Cases that are required of both backends and passed on both.
    common: usize,
    pending: usize,
    complete: bool,
    defects: Vec<String>,
}

fn records<'a>(suite: &Value, digest: &str, backend: &str, report: &'a Value, revision: Option<&str>,
               schema: &Schema) -> Result<BTreeMap<&'a str, &'a Value>> {
    schema.validate(report)?;
    if report["backend"] != backend || report["suite_sha256"] != digest {
        return Err(format!("wrong backend or suite digest in the {backend} report"));
    }
    if let Some(revision) = revision {
        if !is_commit(revision) {
            return Err(format!("the expected {backend} revision is not a commit SHA"));
        }
        if report["source_revision"] != revision {
            return Err(format!("stale {backend} report: it is for another revision"));
        }
    }
    let results = report["results"].as_array().map(Vec::as_slice).unwrap_or_default();
    let found: BTreeMap<_, _> = results.iter().map(|result| (text(result, "id"), result)).collect();
    let complete = cases(suite).iter().all(|case| found.contains_key(text(case, "id")));
    if found.len() != results.len() || found.len() != cases(suite).len() || !complete {
        return Err(format!("duplicate, missing or extra case ids in the {backend} report"));
    }
    Ok(found)
}

fn defect(case: &Value, backend: &str, record: &Value) -> Option<String> {
    let (observed, class) = (record.get("observed_exit"), record.get("diagnostic_class"));
    if case["backends"][backend] == "pending" {
        let plain = record["status"] == "pending" && observed.is_none() && class.is_none()
            && record.get("detail") == case.get("pending_reason");
        return (!plain).then(|| "malformed pending record".into());
    }
    if record["status"] != "pass" {
        return Some(format!("required case has status {}", text(record, "status")));
    }
    let proven = if case["kind"] == "native_exit" {
        observed == case.get("expected_exit") && class.is_none()
    } else {
        class == case.get("diagnostic_class") && observed.is_none()
    };
    if !proven {
        return Some("wrong evidence".into());
    }
    (!text(record, "detail").is_empty()).then(|| "a passing record has an error detail".into())
}

/// `strict` asks whether the whole suite passes on both backends. Even then it
/// says nothing about language features that are not in the suite.
fn compare(suite: &Value, digest: &str, reports: [&Value; 2], revisions: [Option<&str>; 2], strict: bool,
           schema: &Schema) -> Result<Summary> {
    if strict && revisions.contains(&None) {
        return Err("--require-suite-parity needs --llvm-revision and --graal-revision".into());
    }
    let mut by_backend = Vec::new();
    for ((backend, report), revision) in BACKENDS.into_iter().zip(reports).zip(revisions) {
        by_backend.push(records(suite, digest, backend, report, revision, schema)?);
    }
    let mut summary = Summary { common: 0, pending: 0, complete: false, defects: Vec::new() };
    for case in cases(suite) {
        let id = text(case, "id");
        let mut passed = 0;
        for (backend, records) in BACKENDS.into_iter().zip(&by_backend) {
            let record = records[id];
            match defect(case, backend, record) {
                Some(problem) => summary.defects.push(format!("{id} {backend}: {problem}")),
                None if record["status"] == "pending" => summary.pending += 1,
                None => passed += 1,
            }
        }
        summary.common += usize::from(passed == 2);
    }
    summary.complete = summary.common == cases(suite).len() && summary.defects.is_empty();
    if strict && !summary.complete {
        summary.defects.push("the suite is not complete on both backends".into());
    }
    Ok(summary)
}

pub fn main(root: &Path, raw: &[String]) -> Result<bool> {
    let valued = ["llvm", "graal", "llvm-revision", "graal-revision"];
    let args = Args::parse(raw, &valued, &["require-suite-parity"])?;
    let (suite, digest) = semantics::load_suite(root)?;
    let schema = Schema::load(&root.join("report.schema.json"))?;
    let llvm = read_json(Path::new(args.required("llvm")?))?;
    let graal = read_json(Path::new(args.required("graal")?))?;
    let revisions = [args.get("llvm-revision"), args.get("graal-revision")];
    let strict = args.has("require-suite-parity");
    let summary = compare(&suite, &digest, [&llvm, &graal], revisions, strict, &schema)?;
    for defect in &summary.defects {
        eprintln!("FAIL: {defect}");
    }
    println!("COMMON_VERIFIED={} SUITE_TOTAL={} BACKEND_PENDING={} SUITE_COMPLETE={} DEFECTS={}", summary.common,
        cases(&suite).len(), summary.pending, if summary.complete { "yes" } else { "no" }, summary.defects.len());
    Ok(summary.defects.is_empty())
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    const LLVM: &str = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    const GRAAL: &str = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
    const PINNED: [Option<&str>; 2] = [Some(LLVM), Some(GRAAL)];

    struct Bench { suite: Value, reports: [Value; 2], schema: Schema }

    fn record(case: &Value, backend: &str) -> Value {
        if case["backends"][backend] == "pending" {
            json!({"id": case["id"], "status": "pending", "detail": case["pending_reason"]})
        } else if case["kind"] == "diagnostic" {
            json!({"id": case["id"], "status": "pass", "diagnostic_class": case["diagnostic_class"], "detail": ""})
        } else {
            json!({"id": case["id"], "status": "pass", "observed_exit": case["expected_exit"], "detail": ""})
        }
    }

    impl Bench {
        /// Reports in which every case does what `edit` makes the suite say.
        fn new(edit: impl Fn(&mut Value)) -> Self {
            let root = crate::repository().join("contracts/v1/semantics");
            let (mut suite, _) = semantics::load_suite(&root).unwrap();
            edit(&mut suite);
            let report = |backend: &str, revision: &str| json!({
                "schema_version": "1.1.0", "backend": backend, "suite_sha256": "0".repeat(64),
                "source_revision": revision,
                "results": cases(&suite).iter().map(|case| record(case, backend)).collect::<Vec<_>>()});
            let reports = [report("llvm", LLVM), report("graal", GRAAL)];
            Self { suite, reports, schema: Schema::load(&root.join("report.schema.json")).unwrap() }
        }

        fn compare(&self, revisions: [Option<&str>; 2], strict: bool) -> Result<Summary> {
            let [llvm, graal] = &self.reports;
            compare(&self.suite, &"0".repeat(64), [llvm, graal], revisions, strict, &self.schema)
        }

        fn defects(&self) -> usize {
            self.compare([None; 2], false).unwrap().defects.len()
        }

        fn result(&mut self, backend: usize, wanted: impl Fn(&Value) -> bool) -> &mut Value {
            let results = self.reports[backend]["results"].as_array_mut().unwrap();
            results.iter_mut().find(|result| wanted(result)).unwrap()
        }
    }

    fn set_all(suite: &mut Value, state: &str) {
        for case in suite["cases"].as_array_mut().unwrap() {
            case["backends"] = json!({"llvm": state, "graal": "required"});
            case.as_object_mut().unwrap().remove("pending_reason");
        }
    }

    fn one_pending(suite: &mut Value) {
        set_all(suite, "required");
        suite["cases"][0]["backends"]["llvm"] = "pending".into();
        suite["cases"][0]["pending_reason"] = "synthetic pending case".into();
    }

    #[test]
    fn a_pending_case_is_incomplete_and_fails_only_the_strict_check() {
        let bench = Bench::new(one_pending);
        let loose = bench.compare([None; 2], false).unwrap();
        assert!(!loose.complete && loose.defects.is_empty() && loose.pending == 1);
        assert_eq!(loose.common, cases(&bench.suite).len() - 1);
        assert_eq!(bench.compare(PINNED, true).unwrap().defects.len(), 1);
    }

    #[test]
    fn the_checked_in_inventory_is_complete_exactly_when_nothing_is_pending() {
        let bench = Bench::new(|_| ());
        let pending: usize = cases(&bench.suite).iter()
            .map(|case| BACKENDS.iter().filter(|b| case["backends"][**b] == "pending").count()).sum();
        let summary = bench.compare(PINNED, true).unwrap();
        assert_eq!((summary.pending, summary.complete), (pending, pending == 0));
    }

    #[test]
    fn a_complete_suite_passes_the_strict_check() {
        let summary = Bench::new(|suite| set_all(suite, "required")).compare(PINNED, true).unwrap();
        assert!(summary.complete && summary.defects.is_empty() && summary.pending == 0);
    }

    #[test]
    fn revisions_are_required_and_must_match() {
        let bench = Bench::new(|_| ());
        assert!(bench.compare([Some(LLVM), None], true).unwrap_err().contains("needs"));
        assert!(bench.compare([Some(GRAAL), None], false).unwrap_err().contains("stale llvm report"));
        assert!(bench.compare([Some("short"), None], false).is_err());
    }

    #[test]
    fn a_pending_record_cannot_carry_evidence() {
        for (name, value) in [("observed_exit", json!(0)), ("diagnostic_class", json!("unknown_name")), ("detail", json!("other"))] {
            let mut bench = Bench::new(one_pending);
            assert_eq!(bench.defects(), 0);
            bench.result(0, |r| r["status"] == "pending")[name] = value;
            assert_eq!(bench.defects(), 1, "{name}");
        }
    }

    #[test]
    fn a_passing_record_needs_exactly_its_own_evidence() {
        let changes: [(&str, &str, Value); 6] = [
            ("diagnostic_class", "observed_exit", json!(0)),
            ("diagnostic_class", "diagnostic_class", json!("other")),
            ("observed_exit", "diagnostic_class", json!("unknown_name")),
            ("observed_exit", "observed_exit", json!(126)),
            ("observed_exit", "detail", json!("error")),
            ("observed_exit", "status", json!("fail")),
        ];
        for (kind, name, value) in changes {
            let mut bench = Bench::new(|suite| set_all(suite, "required"));
            bench.result(0, |r| r.get(kind).is_some())[name] = value;
            assert_eq!(bench.defects(), 1, "{kind} {name}");
        }
    }

    #[test]
    fn reports_must_belong_to_this_suite_and_list_each_case_once() {
        let broken: [fn(&mut Value); 5] = [
            |report| report["suite_sha256"] = "1".repeat(64).into(),
            |report| report["backend"] = "graal".into(),
            |report| report["extra"] = 1.into(),
            |report| drop(report["results"].as_array_mut().unwrap().pop()),
            |report| report["results"][1] = report["results"][0].clone(),
        ];
        for edit in broken {
            let mut bench = Bench::new(|_| ());
            edit(&mut bench.reports[0]);
            assert!(bench.compare([None; 2], false).is_err());
        }
    }
}
