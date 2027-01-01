//! The part of JSON Schema 2020-12 that the contract schemas use.
//!
//! A keyword this does not know is an error, so a schema cannot ask for a check
//! that is silently skipped.

use crate::Result;
use regex::Regex;
use serde_json::{Map, Value};

pub struct Schema {
    root: Value,
}

impl Schema {
    pub fn new(root: Value) -> Result<Self> {
        let schema = Self { root };
        schema.check_schema(&schema.root, "#", 0)?;
        Ok(schema)
    }

    pub fn load(path: &std::path::Path) -> Result<Self> {
        Self::new(crate::read_json(path)?).map_err(|e| format!("{}: {e}", path.display()))
    }

    pub fn validate(&self, value: &Value) -> Result<()> {
        self.check(&self.root, value, "$")
    }

    fn target(&self, reference: &str) -> Result<&Value> {
        reference.strip_prefix('#').and_then(|pointer| self.root.pointer(pointer))
            .ok_or_else(|| format!("unknown reference {reference}"))
    }

    fn check_schema(&self, schema: &Value, at: &str, depth: usize) -> Result<()> {
        if depth > 64 {
            return Err(format!("{at}: nested too deeply"));
        }
        let rules = schema.as_object().ok_or_else(|| format!("{at}: a schema must be an object"))?;
        for (word, rule) in rules {
            let at = format!("{at}/{word}");
            let good = match word.as_str() {
                "$schema" => rule == "https://json-schema.org/draft/2020-12/schema",
                "$id" | "title" | "description" => rule.is_string(),
                "const" => true,
                "enum" => rule.is_array(),
                "type" => matches!(rule.as_str(), Some("object" | "array" | "string" | "integer" | "boolean")),
                "required" => rule.as_array().is_some_and(|names| names.iter().all(Value::is_string)),
                "additionalProperties" => rule.is_boolean(),
                "minimum" | "maximum" => rule.is_i64(),
                "minLength" | "maxLength" | "minItems" => rule.is_u64(),
                "pattern" => {
                    Regex::new(rule.as_str().unwrap_or("(")).map_err(|e| format!("{at}: {e}"))?;
                    true
                }
                "$ref" => self.target(rule.as_str().unwrap_or_default()).map_err(|e| format!("{at}: {e}")).is_ok(),
                "properties" | "$defs" => {
                    for (name, inner) in rule.as_object().ok_or_else(|| format!("{at}: must be an object"))? {
                        self.check_schema(inner, &format!("{at}/{name}"), depth + 1)?;
                    }
                    true
                }
                "allOf" => {
                    for inner in rule.as_array().ok_or_else(|| format!("{at}: must be an array"))? {
                        self.check_schema(inner, &at, depth + 1)?;
                    }
                    true
                }
                "items" | "not" | "if" => {
                    self.check_schema(rule, &at, depth + 1)?;
                    true
                }
                "then" => {
                    self.check_schema(rule, &at, depth + 1)?;
                    rules.contains_key("if")
                }
                _ => return Err(format!("{at}: keyword is not supported")),
            };
            if !good {
                return Err(format!("{at}: invalid value {rule}"));
            }
        }
        Ok(())
    }

    fn check(&self, schema: &Value, value: &Value, at: &str) -> Result<()> {
        let rules = schema.as_object().expect("checked when loaded");
        for (word, rule) in rules {
            self.rule(rules, word, rule, value, at)?;
        }
        Ok(())
    }

    /// As in JSON Schema, a rule for one type accepts values of other types.
    fn rule(&self, rules: &Map<String, Value>, word: &str, rule: &Value, value: &Value, at: &str) -> Result<()> {
        let fail = || Err(format!("{at}: {value} violates {word} {rule}"));
        let ok = match word {
            "type" => match rule.as_str() {
                Some("object") => value.is_object(),
                Some("array") => value.is_array(),
                Some("string") => value.is_string(),
                Some("boolean") => value.is_boolean(),
                _ => value.is_i64() || value.is_u64(),
            },
            "const" => rule == value,
            "enum" => rule.as_array().is_some_and(|all| all.contains(value)),
            "pattern" => value.as_str().is_none_or(|text| {
                Regex::new(rule.as_str().unwrap_or_default()).is_ok_and(|pattern| pattern.is_match(text))
            }),
            "minLength" => value.as_str().is_none_or(|text| text.chars().count() as u64 >= rule.as_u64().unwrap_or(0)),
            "maxLength" => value.as_str().is_none_or(|text| text.chars().count() as u64 <= rule.as_u64().unwrap_or(0)),
            "minimum" => value.as_i64().is_none_or(|n| n >= rule.as_i64().unwrap_or(0)),
            "maximum" => !value.is_u64() && !value.is_i64() || value.as_i64().is_some_and(|n| n <= rule.as_i64().unwrap_or(0)),
            "minItems" => value.as_array().is_none_or(|items| items.len() as u64 >= rule.as_u64().unwrap_or(0)),
            "required" => value.as_object().is_none_or(|fields| {
                rule.as_array().is_some_and(|names| names.iter().all(|n| fields.contains_key(n.as_str().unwrap_or_default())))
            }),
            "additionalProperties" => rule == true || value.as_object().is_none_or(|fields| {
                fields.keys().all(|name| rules.get("properties").is_some_and(|known| known.get(name).is_some()))
            }),
            "properties" => {
                if let (Some(known), Some(fields)) = (rule.as_object(), value.as_object()) {
                    for (name, inner) in known {
                        if let Some(field) = fields.get(name) {
                            self.check(inner, field, &format!("{at}.{name}"))?;
                        }
                    }
                }
                true
            }
            "items" => {
                for (index, item) in value.as_array().into_iter().flatten().enumerate() {
                    self.check(rule, item, &format!("{at}[{index}]"))?;
                }
                true
            }
            "allOf" => {
                for inner in rule.as_array().into_iter().flatten() {
                    self.check(inner, value, at)?;
                }
                true
            }
            "$ref" => {
                self.check(self.target(rule.as_str().unwrap_or_default())?, value, at)?;
                true
            }
            "not" => self.check(rule, value, at).is_err(),
            "if" => {
                if let (Ok(()), Some(then)) = (self.check(rule, value, at), rules.get("then")) {
                    self.check(then, value, at)?;
                }
                true
            }
            _ => true, // annotations, and "then", which "if" applies
        };
        if ok { Ok(()) } else { fail() }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    #[test]
    fn every_keyword_accepts_and_rejects() {
        for (schema, good, bad) in [
            (json!({"type": "object"}), json!({}), json!([])),
            (json!({"type": "array"}), json!([]), json!({})),
            (json!({"type": "string"}), json!("x"), json!(1)),
            (json!({"type": "integer"}), json!(1), json!(1.5)),
            (json!({"type": "boolean"}), json!(true), json!(0)),
            (json!({"const": "1.0.0"}), json!("1.0.0"), json!("1.0.1")),
            (json!({"enum": ["a", 2]}), json!(2), json!("b")),
            (json!({"pattern": "^[a-z]+$"}), json!("abc"), json!("aB")),
            (json!({"minLength": 2}), json!("éé"), json!("é")),
            (json!({"maxLength": 2}), json!("éé"), json!("ééé")),
            (json!({"minimum": 0}), json!(0), json!(-1)),
            (json!({"maximum": 5}), json!(5), json!(u64::MAX)),
            (json!({"minItems": 1}), json!([1]), json!([])),
            (json!({"required": ["a"]}), json!({"a": null}), json!({"b": 1})),
            (json!({"properties": {"a": {"const": 1}}}), json!({"b": 2}), json!({"a": 2})),
            (json!({"properties": {"a": {}}, "additionalProperties": false}), json!({"a": 1}), json!({"b": 1})),
            (json!({"items": {"type": "integer"}}), json!([1, 2]), json!([1, "2"])),
            (json!({"allOf": [{"minimum": 1}, {"maximum": 3}]}), json!(2), json!(4)),
            (json!({"$defs": {"n": {"const": 1}}, "$ref": "#/$defs/n"}), json!(1), json!(2)),
            (json!({"not": {"const": 1}}), json!(2), json!(1)),
            (json!({"if": {"required": ["a"]}, "then": {"required": ["b"]}}), json!({}), json!({"a": 1})),
        ] {
            let checked = Schema::new(schema.clone()).unwrap();
            assert_eq!(checked.validate(&good), Ok(()), "{schema}");
            assert!(checked.validate(&bad).is_err(), "{schema}");
        }
    }

    #[test]
    fn a_schema_with_an_unknown_or_malformed_rule_is_refused() {
        for schema in [
            json!({"oneOf": []}), json!({"properties": {"a": {"format": "date"}}}), json!({"pattern": "("}),
            json!({"$ref": "#/$defs/none"}), json!({"type": "number"}), json!({"then": {}}), json!([]),
            json!({"$schema": "http://json-schema.org/draft-07/schema#"}),
        ] {
            assert!(Schema::new(schema.clone()).is_err(), "{schema}");
        }
    }
}
