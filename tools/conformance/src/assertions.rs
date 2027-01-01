//! Checks the scalar `std/assert` cases in `contracts/assert/v1` against an
//! independent model of what each assertion does. No guest program runs here.

use crate::admission::{cases, text};
use crate::schema::Schema;
use crate::{read_json, Result};
use serde_json::{json, Value};
use std::collections::BTreeSet;
use std::path::Path;

#[derive(PartialEq)]
enum Scalar<'a> {
    Int(i64),
    Bool(bool),
    Text(&'a str),
}

fn scalar(operand: &Value) -> Result<Scalar<'_>> {
    let value = text(operand, "value");
    match text(operand, "kind") {
        "int" => match value.parse::<i64>() {
            // Only one spelling per number: no "+1", "01" or "-0x".
            Ok(number) if number.to_string() == value => Ok(Scalar::Int(number)),
            _ => Err(format!("{value:?} is not a canonical 64-bit int")),
        },
        "bool" => value.parse().map(Scalar::Bool).map_err(|_| format!("{value:?} is not a bool")),
        "string" => Ok(Scalar::Text(value)),
        other => Err(format!("unknown operand kind {other}")),
    }
}

/// What the assertion must do, in the form of a case's `expected`.
fn outcome(case: &Value) -> Result<Value> {
    let operation = text(case, "operation");
    let throws = operation == "fail" || operation.ends_with("_throws");
    let operands = case["operands"].as_array().map(Vec::as_slice).unwrap_or_default();
    let operands = operands.iter().map(scalar).collect::<Result<Vec<_>>>()?;
    let (holds, message) = match (operation.trim_end_matches("_throws"), operands.as_slice()) {
        ("equal", [left, right]) => (left == right, "Assert.equal: values are not equal"),
        ("not_equal", [left, right]) => (left != right, "Assert.not_equal: values are equal"),
        // These cases are scalar only, and a scalar's identity is its value.
        ("same", [left, right]) => (left == right, "Assert.same: values do not have the same identity"),
        ("true", [Scalar::Bool(value)]) => (*value, "Assert.true: expected true"),
        ("false", [Scalar::Bool(value)]) => (!*value, "Assert.false: expected false"),
        ("fail", [Scalar::Text(message)]) => (false, *message),
        _ => return Err(format!("wrong operands for {operation}")),
    };
    Ok(match (throws && !holds, case["trapped"] == true) {
        (false, _) => json!({"kind": "returned", "boolean": holds}),
        (true, true) => json!({"kind": "none"}),
        (true, false) => json!({"kind": "throw", "message_contains": message}),
    })
}

fn check(suite: &Value, schema: &Schema) -> Result<()> {
    schema.validate(suite)?;
    let mut ids = BTreeSet::new();
    for case in cases(suite) {
        let id = text(case, "id");
        if !ids.insert(id) {
            return Err(format!("duplicate case: {id}"));
        }
        let wanted = outcome(case).map_err(|e| format!("{id}: {e}"))?;
        if case["expected"] != wanted {
            return Err(format!("{id}: expected must be {wanted}"));
        }
    }
    Ok(())
}

fn load(root: &Path) -> Result<(Value, Schema)> {
    Ok((read_json(&root.join("cases.json"))?, Schema::load(&root.join("cases.schema.json"))?))
}

pub fn main(root: &Path, raw: &[String]) -> Result<bool> {
    if !raw.is_empty() {
        return Err("assertions takes no option".into());
    }
    let (suite, schema) = load(root)?;
    check(&suite, &schema)?;
    println!("ASSERT_CASES_PASS cases={}", cases(&suite).len());
    Ok(true)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn checked_in() -> (Value, Schema) {
        load(&crate::repository().join("contracts/assert/v1")).unwrap()
    }

    #[test]
    fn the_checked_in_cases_match_the_model() {
        let (suite, schema) = checked_in();
        assert_eq!(check(&suite, &schema), Ok(()));
        assert!(!cases(&suite).is_empty());
    }

    #[test]
    fn the_schema_refuses_malformed_suites() {
        let changes: [fn(&mut Value); 10] = [
            |suite| drop(suite.as_object_mut().unwrap().remove("schema_version")),
            |suite| suite["schema_version"] = "2.0.0".into(),
            |suite| drop(suite["cases"][0].as_object_mut().unwrap().remove("id")),
            |suite| suite["cases"][0]["unknown"] = true.into(),
            |suite| suite["cases"][0]["operation"] = "unknown".into(),
            |suite| suite["cases"][0]["trapped"] = "false".into(),
            |suite| suite["cases"][0]["operands"][0]["kind"] = "float".into(),
            |suite| suite["cases"][0]["operands"][0]["value"] = 123.into(),
            |suite| suite["cases"][0]["expected"]["boolean"] = "true".into(),
            |suite| suite["cases"][0]["operands"] = "not-an-array".into(),
        ];
        for (index, change) in changes.into_iter().enumerate() {
            let (mut suite, schema) = checked_in();
            change(&mut suite);
            assert!(schema.validate(&suite).is_err(), "change {index}");
        }
    }

    #[test]
    fn a_wrong_expectation_or_operand_is_refused() {
        let case = |operation: &str, trapped: bool, operands: Value| {
            outcome(&json!({"operation": operation, "trapped": trapped, "operands": operands}))
        };
        let int = |value: &str| json!({"kind": "int", "value": value});
        let bool = |value: &str| json!({"kind": "bool", "value": value});
        assert_eq!(case("equal", false, json!([int("9"), int("9")])), Ok(json!({"kind": "returned", "boolean": true})));
        assert_eq!(case("equal_throws", true, json!([int("9"), int("8")])), Ok(json!({"kind": "none"})));
        assert_eq!(case("true_throws", false, json!([bool("false")])),
            Ok(json!({"kind": "throw", "message_contains": "Assert.true: expected true"})));
        for value in ["01", "+1", "-0", "9223372036854775808", "", "1.0"] {
            assert!(case("equal", false, json!([int(value), int("1")])).is_err(), "{value}");
        }
        assert!(case("true", false, json!([bool("True")])).is_err());
        assert!(case("true", false, json!([int("1")])).is_err());
        assert!(case("equal", false, json!([int("1")])).is_err());
        assert!(case("fail", false, json!([int("1")])).is_err());
        let (mut suite, schema) = checked_in();
        suite["cases"][0]["expected"]["boolean"] = false.into();
        assert!(check(&suite, &schema).is_err());
        let (mut suite, schema) = checked_in();
        suite["cases"][1]["id"] = suite["cases"][0]["id"].clone();
        assert!(check(&suite, &schema).unwrap_err().contains("duplicate"));
    }
}
