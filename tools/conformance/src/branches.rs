//! Checks the control-flow graph the compiler reports (`--index-cfg-v1`) for
//! a branch on a constant, and runs the same program.

use crate::args::Args;
use crate::process::{self, Outcome};
use crate::{hex, Result, Workspace};
use serde_json::Value;
use sha2::{Digest, Sha256};
use std::path::Path;
use std::time::Duration;

/// The entry of `main` branches on the constant `taken`, to one block that
/// returns `yes` and one that returns `no`.
fn check(document: &Value, source: &str, taken: bool, yes: i32, no: i32) -> Result<()> {
    let need = |holds: bool, what: &str| {
        if holds { Ok(()) } else { Err(format!("{what} in {document}")) }
    };
    need(document["source_sha256"] == hex(Sha256::digest(source)), "the digest is of another source")?;
    let function = &document["functions"][0];
    let find = |list: &Value, id: &Value| {
        list.as_array().and_then(|items| items.iter().find(|item| &item["id"] == id)).cloned().unwrap_or_default()
    };
    let entry = find(&function["blocks"], &function["entry"]);
    need(entry["term"]["op"] == "branch", "no branch")?;
    let condition = find(&entry["ops"], &entry["term"]["condition"]);
    need(condition["op"] == "ConstantBool" && condition["boolean"] == taken, "wrong condition")?;
    for (edge, value) in [("yes", yes), ("no", no)] {
        let block = find(&function["blocks"], &entry["term"][edge]["target"]);
        need(block["term"]["op"] == "return", "an arm does not return")?;
        let result = find(&block["ops"], &block["term"]["value"]);
        need(result["op"] == "ConstantI64" && result["integer"] == value.to_string(), "wrong result")?;
    }
    Ok(())
}

fn succeed(argv: &[&str], folder: &Path) -> Result<Outcome> {
    let argv: Vec<String> = argv.iter().map(|word| word.to_string()).collect();
    let outcome = process::run(&argv, folder, b"", Duration::from_secs(30));
    match outcome.finished()? {
        0 => Ok(outcome),
        code => Err(format!("{argv:?} ended with {code}: {}", outcome.err())),
    }
}

pub fn main(raw: &[String]) -> Result<bool> {
    let args = Args::parse(raw, &["compiler", "clang"], &[])?;
    let (compiler, clang) = (args.required("compiler")?, args.required("clang")?);
    let workspace = Workspace::new("atto-branches")?;
    let folder = workspace.0.as_path();
    for taken in [true, false] {
        for (yes, no) in [(0, 1), (42, 7), (7, 42)] {
            let source = format!("fnc main():int{{if {taken} {{return {yes};}} else {{return {no};}}}}\n");
            std::fs::write(folder.join("main.atto"), &source).map_err(|e| e.to_string())?;
            let index = || succeed(&[compiler, "--index-cfg-v1", "main.atto", "logical"], folder);
            let graph = index()?.stdout;
            if graph != index()?.stdout {
                return Err(format!("two runs report different graphs for {source}"));
            }
            check(&serde_json::from_slice(&graph).map_err(|e| e.to_string())?, &source, taken, yes, no)?;

            let ir = succeed(&[compiler, "main.atto"], folder)?.stdout;
            std::fs::write(folder.join("main.ll"), ir).map_err(|e| e.to_string())?;
            for level in ["-O0", "-O2"] {
                succeed(&[clang, level, "-Wno-override-module", "main.ll", "-o", "guest"], folder)?;
                let guest = process::run(&["./guest".into()], folder, b"", Duration::from_secs(30));
                let expected = if taken { yes } else { no };
                if guest.finished()? != expected || !guest.stdout.is_empty() || !guest.stderr.is_empty() {
                    return Err(format!("{level}: expected {expected}, got {guest:?} for {source}"));
                }
            }
        }
    }
    println!("constant branches: 6 graphs and 12 guest runs passed");
    Ok(true)
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    fn graph(source: &str) -> Value {
        let arm = |id: &str, value: u32, integer: &str| {
            json!({"id": id, "ops": [{"id": value, "op": "ConstantI64", "integer": integer}],
                   "term": {"op": "return", "value": value}})
        };
        json!({"source_sha256": hex(Sha256::digest(source)), "functions": [{"entry": "entry", "blocks": [
            {"id": "entry", "ops": [{"id": 0, "op": "ConstantBool", "boolean": true}],
             "term": {"op": "branch", "condition": 0, "yes": {"target": "b1"}, "no": {"target": "b2"}}},
            arm("b1", 1, "42"), arm("b2", 2, "7")]}]})
    }

    #[test]
    fn a_wrong_graph_is_found_out() {
        let good = graph("x");
        assert_eq!(check(&good, "x", true, 42, 7), Ok(()));
        for (source, taken, yes, no) in [("y", true, 42, 7), ("x", false, 42, 7), ("x", true, 7, 42)] {
            assert!(check(&good, source, taken, yes, no).is_err());
        }
        for (path, value) in [
            ("/functions/0/blocks/0/term/op", json!("return")),
            ("/functions/0/blocks/0/term/condition", json!(1)),
            ("/functions/0/blocks/0/term/no/target", json!("b1")),
            ("/functions/0/blocks/2/term/op", json!("jump")),
            ("/functions/0/blocks/2/ops/0/op", json!("ConstantBool")),
        ] {
            let mut bad = good.clone();
            *bad.pointer_mut(path).expect(path) = value;
            assert!(check(&bad, "x", true, 42, 7).is_err(), "{path}");
        }
        assert!(check(&json!({}), "x", true, 42, 7).is_err());
    }
}
