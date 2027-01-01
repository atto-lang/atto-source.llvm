//! Checks recorded actor traces against the actor protocol.
//!
//! A valid trace says nothing by itself: `trace-probe` runs the native runtime
//! and checks the traces that it writes.

use crate::admission::text;
use crate::args::Args;
use crate::schema::Schema;
use crate::{clip, process, read_json, Result};
use serde_json::Value;
use std::collections::{BTreeMap, BTreeSet};
use std::path::Path;
use std::time::Duration;

const MOST_EVENTS: usize = 100_000;

#[derive(Debug, PartialEq)]
pub struct Metrics {
    pub events: usize,
    pub actors: usize,
    pub sent: usize,
    pub received: usize,
}

fn events(trace: &Value) -> &[Value] {
    trace["events"].as_array().map(Vec::as_slice).unwrap_or_default()
}

fn load_schema(root: &Path) -> Result<Schema> {
    Schema::load(&root.join("trace.schema.json"))
}

pub fn check(trace: &Value, schema: &Schema) -> Result<Metrics> {
    schema.validate(trace)?;
    let events = events(trace);
    if events.len() > MOST_EVENTS {
        return Err("the trace is too long".into());
    }
    let (mut live, mut ended) = (BTreeSet::new(), BTreeSet::new());
    let (mut messages, mut received, mut owners) = (BTreeMap::new(), BTreeSet::new(), BTreeMap::new());
    for (index, event) in events.iter().enumerate() {
        let (kind, actor) = (text(event, "kind"), text(event, "actor"));
        let (message, resource) = (text(event, "message_id"), text(event, "resource"));
        let fail = |problem: &str| Err(format!("event {index} ({kind} by {actor}): {problem}"));
        if event["seq"].as_u64() != Some(index as u64) {
            return fail("out of sequence");
        }
        let extra: &[&str] = match kind {
            "send" => &["target", "message_id"],
            "admit" | "receive" => &["message_id"],
            "exclusive_acquire" | "exclusive_release" => &["resource"],
            _ => &[],
        };
        let known = |name: &String| ["seq", "kind", "actor"].contains(&name.as_str()) || extra.contains(&name.as_str());
        if !event.as_object().is_some_and(|fields| fields.keys().all(known)) {
            return fail("a field that this kind does not have");
        }
        if kind == "spawn" {
            if ended.contains(actor) || !live.insert(actor) {
                return fail("spawned twice");
            }
            continue;
        }
        if !live.contains(actor) {
            return fail("not a live actor");
        }
        match kind {
            "admit" | "send" => {
                let target = if kind == "send" { text(event, "target") } else { actor };
                if !live.contains(target) {
                    return fail("the target is not live");
                }
                if messages.insert(message, target).is_some() {
                    return fail("the message id is already used");
                }
            }
            "receive" => {
                if messages.get(message) != Some(&actor) || !received.insert(message) {
                    return fail("not sent, sent to another actor, or received twice");
                }
            }
            "exclusive_acquire" => {
                if owners.insert(resource, actor).is_some() {
                    return fail("the resource already has an owner");
                }
            }
            "exclusive_release" => {
                if owners.remove(resource) != Some(actor) {
                    return fail("released by another actor than the owner");
                }
            }
            "terminate" => {
                if owners.values().any(|owner| *owner == actor) {
                    return fail("ended while it owns a resource");
                }
                live.remove(actor);
                ended.insert(actor);
            }
            _ => return fail("unknown kind"),
        }
    }
    if trace["complete"] == true {
        let open = [(live.len(), "live actors"), (owners.len(), "owned resources"),
            (messages.len() - received.len(), "undelivered messages")];
        for (count, what) in open {
            if count != 0 {
                return Err(format!("a complete trace has {count} {what}"));
            }
        }
    }
    Ok(Metrics { events: events.len(), actors: live.len() + ended.len(), sent: messages.len(), received: received.len() })
}

pub fn validate_main(root: &Path, raw: &[String]) -> Result<bool> {
    let args = Args::parse(raw, &[], &["schema-only"])?;
    if args.rest.is_empty() != args.has("schema-only") {
        return Err("give traces or --schema-only".into());
    }
    let schema = load_schema(root)?;
    if args.rest.is_empty() {
        println!("TRACE_SCHEMA_OK");
    }
    let mut good = true;
    for name in &args.rest {
        match read_json(Path::new(name)).and_then(|trace| check(&trace, &schema)) {
            Ok(metrics) => println!("{name} {metrics:?}"),
            Err(error) => {
                eprintln!("TRACE_INVALID: {name}: {error}");
                good = false;
            }
        }
    }
    Ok(good)
}

/// The probe admits 24 messages to one actor, which receives them in order.
fn check_probe(output: &[u8], schema: &Schema) -> Result<()> {
    let trace: Value = serde_json::from_slice(output).map_err(|e| format!("not JSON: {e}"))?;
    let metrics = check(&trace, schema)?;
    let wanted: Vec<String> = (1..=24).map(|n| format!("m{n}")).collect();
    for kind in ["admit", "receive"] {
        let ids: Vec<_> = events(&trace).iter().filter(|e| e["kind"] == kind).map(|e| text(e, "message_id")).collect();
        if ids != wanted {
            return Err(format!("wrong {kind} messages: {ids:?}"));
        }
    }
    if metrics != (Metrics { events: 50, actors: 1, sent: 24, received: 24 }) {
        return Err(format!("wrong event counts: {metrics:?}"));
    }
    Ok(())
}

pub fn probe_main(root: &Path, raw: &[String]) -> Result<bool> {
    let args = Args::parse(raw, &["binary", "repeat", "timeout"], &[])?;
    let binary = args.required("binary")?;
    let binary = std::fs::canonicalize(binary).map_err(|e| format!("{binary}: {e}"))?;
    let repeat = args.number("repeat", 8, 1, 100)?;
    let limit = Duration::from_secs(args.number("timeout", 12, 1, 300)?);
    let schema = load_schema(root)?;
    let argv = [binary.to_string_lossy().into_owned(), "--trace".into()];
    for round in 1..=repeat {
        let run = process::run(&argv, Path::new("."), b"", limit);
        let result = match run.finished() {
            Ok(0) if run.stderr.is_empty() => check_probe(&run.stdout, &schema),
            Ok(code) => Err(format!("exit={code} stderr={:?}", clip(&run.err(), 300))),
            Err(error) => Err(error),
        };
        if let Err(error) = result {
            eprintln!("NATIVE_ACTOR_TRACE FAIL: round {round}: {error}");
            return Ok(false);
        }
    }
    println!("NATIVE_ACTOR_TRACE passed={repeat}/{repeat} messages={}", 24 * repeat);
    Ok(true)
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    fn trace(events: Vec<Value>) -> Value {
        let mut events = events;
        for (index, event) in events.iter_mut().enumerate() {
            event["seq"] = index.into();
        }
        json!({"schema_version": "1.0.0", "complete": true, "events": events})
    }

    fn run(trace: &Value) -> Result<Metrics> {
        check(trace, &load_schema(&crate::repository().join("contracts/v1/semantics/traces")).unwrap())
    }

    fn good() -> Vec<Value> {
        vec![
            json!({"kind": "spawn", "actor": "alice"}),
            json!({"kind": "spawn", "actor": "bob"}),
            json!({"kind": "exclusive_acquire", "actor": "alice", "resource": "account"}),
            json!({"kind": "send", "actor": "alice", "target": "bob", "message_id": "m1"}),
            json!({"kind": "receive", "actor": "bob", "message_id": "m1"}),
            json!({"kind": "exclusive_release", "actor": "alice", "resource": "account"}),
            json!({"kind": "terminate", "actor": "bob"}),
            json!({"kind": "terminate", "actor": "alice"}),
        ]
    }

    #[test]
    fn a_good_trace_is_measured() {
        assert_eq!(run(&trace(good())), Ok(Metrics { events: 8, actors: 2, sent: 1, received: 1 }));
    }

    #[test]
    fn each_broken_rule_is_refused() {
        let insert = |at: usize, event: Value| { let mut all = good(); all.insert(at, event); all };
        let change = |at: usize, name: &str, value: Value| { let mut all = good(); all[at][name] = value; all };
        let replace = |at: usize, event: Value| { let mut all = good(); all[at] = event; all };
        let without = |at: usize| { let mut all = good(); all.remove(at); all };
        let end = good().len();
        for (rule, events) in [
            ("message received twice", insert(5, json!({"kind": "receive", "actor": "bob", "message_id": "m1"}))),
            ("resource owned twice", insert(3, json!({"kind": "exclusive_acquire", "actor": "bob", "resource": "account"}))),
            ("received by another actor", change(4, "actor", json!("alice"))),
            ("released by another actor", change(5, "actor", json!("bob"))),
            ("ended while owning", replace(5, json!({"kind": "terminate", "actor": "alice"}))),
            ("sent after the end", insert(end, json!({"kind": "send", "actor": "alice", "target": "bob", "message_id": "m2"}))),
            ("spawned twice", change(1, "actor", json!("alice"))),
            ("spawned again after its end", insert(end, json!({"kind": "spawn", "actor": "bob"}))),
            ("unknown kind", change(3, "kind", json!("memory_teleport"))),
            ("extra field", change(1, "resource", json!("account"))),
            ("message id used twice", insert(5, json!({"kind": "send", "actor": "alice", "target": "bob", "message_id": "m1"}))),
            ("message not received", without(4)),
            ("actor not ended", without(7)),
            ("resource not released", without(5)),
            ("target never spawned", change(3, "target", json!("unborn"))),
            ("actor never spawned", insert(4, json!({"kind": "admit", "actor": "ghost", "message_id": "m2"}))),
            ("actor name", change(3, "actor", json!("Unexpected Capital"))),
            ("message id form", change(3, "message_id", json!("bad id with spaces"))),
        ] {
            assert!(run(&trace(events)).is_err(), "{rule}");
        }
        let mut missing = good();
        missing[3].as_object_mut().unwrap().remove("message_id");
        assert!(run(&trace(missing)).is_err());
        for value in [json!(7), json!(-1)] {
            let mut skipped = trace(good());
            skipped["events"][4]["seq"] = value;
            assert!(run(&skipped).is_err());
        }
    }

    #[test]
    fn an_admitted_message_is_delivered_once() {
        let events = vec![
            json!({"kind": "spawn", "actor": "receiver"}),
            json!({"kind": "admit", "actor": "receiver", "message_id": "external_1"}),
            json!({"kind": "receive", "actor": "receiver", "message_id": "external_1"}),
            json!({"kind": "terminate", "actor": "receiver"}),
        ];
        assert_eq!(run(&trace(events.clone())).unwrap().received, 1);
        let mut twice = events.clone();
        twice.insert(2, events[1].clone());
        assert!(run(&trace(twice)).is_err());
    }

    #[test]
    fn a_partial_trace_does_not_claim_delivery() {
        let mut partial = trace(good()[..4].to_vec());
        assert!(run(&partial).is_err());
        partial["complete"] = false.into();
        assert_eq!(run(&partial).unwrap().received, 0);
    }

    #[test]
    fn many_actors_and_messages_in_any_order_are_accepted() {
        let actors = ["alpha", "beta", "gamma"];
        for seed in 0..48usize {
            let mut events: Vec<Value> = actors.iter().map(|name| json!({"kind": "spawn", "actor": name})).collect();
            let mut waiting = Vec::new();
            for i in 0..24usize {
                let (sender, target) = (actors[(seed + i) % 3], actors[(seed * 7 + i * 5) % 3]);
                let id = format!("seed{seed}_msg{i}");
                events.push(json!({"kind": "send", "actor": sender, "target": target, "message_id": id}));
                waiting.push((target, id));
            }
            // 24 and every step here are coprime, so each message is taken once.
            let step = [1, 5, 7, 11, 13, 17, 19, 23][seed % 8];
            for i in 0..24 {
                let (target, id) = &waiting[(seed + i * step) % 24];
                events.push(json!({"kind": "receive", "actor": target, "message_id": id}));
            }
            events.extend(actors.iter().rev().map(|name| json!({"kind": "terminate", "actor": name})));
            assert_eq!(run(&trace(events)), Ok(Metrics { events: 54, actors: 3, sent: 24, received: 24 }));
        }
    }

    #[test]
    fn a_probe_must_report_its_24_messages_in_order() {
        let schema = load_schema(&crate::repository().join("contracts/v1/semantics/traces")).unwrap();
        let probe = |ids: Vec<usize>| {
            let mut events = vec![json!({"kind": "spawn", "actor": "a"})];
            for kind in ["admit", "receive"] {
                events.extend(ids.iter().map(|n| json!({"kind": kind, "actor": "a", "message_id": format!("m{n}")})));
            }
            events.push(json!({"kind": "terminate", "actor": "a"}));
            check_probe(trace(events).to_string().as_bytes(), &schema)
        };
        assert_eq!(probe((1..=24).collect()), Ok(()));
        assert!(probe((1..=23).collect()).is_err());
        assert!(probe((1..=24).rev().collect()).is_err());
        assert!(check_probe(b"", &schema).is_err());
    }
}
