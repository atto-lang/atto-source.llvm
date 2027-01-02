// Source and independent policy oracle only; no guest execution claim.
use serde_json::{json, Value};
use std::{collections::BTreeSet, fs, path::Path, path::PathBuf};

#[path = "../../../src/sha256.rs"]
mod sha256;

const PATHS: [&str; 4] = [
    "stdlib/policy/alloc/arena_lifecycle.atto",
    "stdlib/policy/alloc/scoped_arena.atto",
    "stdlib/policy/core/arena_limits.atto",
    "stdlib/policy/std/arena_advice.atto",
];

fn root() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR")).join("../..")
}

fn contract() -> Value {
    serde_json::from_str(include_str!(
        "../../../contracts/atto-llvm-arena-cleanup-v1.json"
    ))
    .unwrap()
}

fn require_keys(value: &Value, expected: &[&str]) {
    let keys: BTreeSet<_> = value
        .as_object()
        .unwrap()
        .keys()
        .map(String::as_str)
        .collect();
    assert_eq!(keys, expected.iter().copied().collect());
}

fn arena_end_offset(cursor: i64, count: i64, align: i64, limit: i64) -> i64 {
    if cursor < 0
        || count < 0
        || limit < 0
        || cursor > limit
        || align <= 0
        || align & (align - 1) != 0
    {
        return -1;
    }
    if count == 0 {
        return cursor;
    }
    let pad = (-cursor).rem_euclid(align);
    if pad > limit - cursor {
        return -1;
    }
    let aligned = cursor + pad;
    if count > limit - aligned {
        return -1;
    }
    aligned + count
}

fn arena_quiescent(counts: &[Value]) -> bool {
    counts.len() == 5 && counts.iter().all(|count| count.as_i64() == Some(0))
}

fn arena_can_free(args: &[Value]) -> bool {
    args.len() == 7
        && args[0].as_bool() == Some(true)
        && args[1].as_bool() == Some(true)
        && arena_quiescent(&args[2..])
}

fn oracle(name: &str, args: &[Value]) -> Value {
    let int = |index: usize| args[index].as_i64().unwrap();
    match name {
        "arena_end_offset" => {
            assert_eq!(args.len(), 4);
            json!(arena_end_offset(int(0), int(1), int(2), int(3)))
        }
        "arena_quiescent" => json!(arena_quiescent(args)),
        "arena_can_free" => json!(arena_can_free(args)),
        "arena_next_generation" => {
            assert_eq!(args.len(), 2);
            let (generation, maximum) = (int(0), int(1));
            json!(if generation < 1 || maximum < 2 || generation >= maximum {
                -1
            } else {
                generation + 1
            })
        }
        "arena_near_quota" => {
            assert_eq!(args.len(), 3);
            let (used, quota, headroom) = (int(0), int(1), int(2));
            json!(
                used < 0
                    || quota < 0
                    || headroom < 0
                    || used > quota
                    || headroom > quota
                    || used >= quota - headroom
            )
        }
        "arena_can_fit_request" => {
            assert_eq!(args.len(), 3);
            let (used, request, quota) = (int(0), int(1), int(2));
            json!(
                used >= 0 && request >= 0 && quota >= 0 && used <= quota && request <= quota - used
            )
        }
        _ => panic!("unknown arena oracle {name}"),
    }
}

fn forbidden_call(source: &str, name: &str) -> bool {
    source.match_indices(name).any(|(index, _)| {
        let previous = source[..index].chars().next_back();
        let word_boundary = previous.is_none_or(|c| !c.is_alphanumeric() && c != '_');
        word_boundary && source[index + name.len()..].trim_start().starts_with('(')
    })
}

fn validate(payload: &Value) {
    require_keys(
        payload,
        &[
            "schema",
            "status",
            "source_paths",
            "scope",
            "reclamation",
            "cases",
            "negative_gates",
            "evidence",
        ],
    );
    assert_eq!(
        payload["schema"],
        "atto.llvm.local-arena-deterministic-cleanup.v1"
    );
    assert_eq!(payload["status"], "TARGET_SOURCE_ONLY_NOT_GUEST_EXECUTED");
    let scope = &payload["scope"];
    assert_eq!(scope["backend"], "llvm");
    assert_eq!(scope["backend_local"], true);
    assert_eq!(scope["byte_identical_across_compilers_required"], false);
    assert_eq!(scope["public_profiles"], json!(["core", "std"]));
    let evidence = &payload["evidence"];
    for field in [
        "guest_compiled",
        "guest_executed",
        "native_runtime_integrated",
        "no_gc_certified",
        "parity_certified",
    ] {
        assert_eq!(evidence[field], false);
    }
    let results = evidence["backend_results"].as_object().unwrap();
    assert_eq!(results.len(), 11);
    assert!(results.values().all(|result| result == "NOT_EXECUTED"));

    let files = payload["source_paths"].as_array().unwrap();
    assert_eq!(files.len(), PATHS.len());
    let mut sources = Vec::new();
    for (entry, path) in files.iter().zip(PATHS) {
        require_keys(entry, &["path", "sha256", "bytes"]);
        // The exact expected path also excludes absolute paths and traversal.
        assert_eq!(entry["path"], path);
        let source_path = root().join(path);
        assert!(fs::symlink_metadata(&source_path)
            .unwrap()
            .file_type()
            .is_file());
        let bytes = fs::read(source_path).unwrap();
        assert!(!bytes.starts_with(b"\xef\xbb\xbf") && bytes.ends_with(b"\n"));
        assert!(!bytes.contains(&0));
        assert_eq!(entry["bytes"].as_u64(), Some(bytes.len() as u64));
        assert_eq!(entry["sha256"], sha256::hex_digest(&bytes));
        let text = String::from_utf8(bytes).unwrap();
        for name in [
            "syscall",
            "malloc",
            "free",
            "thread",
            "spawn",
            "await",
            "ffi",
            "gc_collect",
        ] {
            assert!(
                !forbidden_call(&text, name),
                "{path}: forbidden call {name}"
            );
        }
        sources.push(text);
    }
    let [alloc, scoped, core, std] = sources.as_slice() else {
        unreachable!("exact source inventory checked above")
    };
    for name in ["arena_alignment_valid", "arena_padding", "arena_end_offset"] {
        assert!(core.contains(&format!("pub fnc {name}(")));
    }
    for name in ["arena_quiescent", "arena_can_free", "arena_next_generation"] {
        assert!(alloc.contains(&format!("pub fnc {name}(")));
    }
    for marker in [
        "if count == 0 do return cursor; fi",
        "if padding > limit - cursor do return -1; fi",
        "if count > limit - aligned do return -1; fi",
    ] {
        assert!(core.contains(marker));
    }
    assert!(alloc
        .contains("if admission_sealed == false || drops_complete == false do return false; fi"));
    assert!(alloc.contains("if generation >= maximum do return -1; fi"));
    for marker in [
        "OwnedArena.create_bounded",
        "OwnedArena.empty",
        "on_drop(): void",
        "self.storage.retire();",
        "ArenaSlice",
        "pub mtd (mut self: ScopedArena) allocate_zeroed",
        "import module limits from \"atto.core/arena_limits\";",
        "throw ArenaAllocationError",
    ] {
        assert!(scoped.contains(marker));
    }
    assert!(std.contains("pub fnc arena_near_quota"));
    assert!(std.contains("pub fnc arena_can_fit_request"));
    for source in [core, alloc, scoped] {
        assert!(!source
            .lines()
            .any(|line| line.starts_with("import ") && line.contains("std")));
    }
    let cases = payload["cases"].as_array().unwrap();
    assert_eq!(cases.len(), 38);
    let gates = payload["negative_gates"].as_array().unwrap();
    assert!(gates.len() >= 15);
    let unique_gates: BTreeSet<_> = gates.iter().map(|gate| gate.as_str().unwrap()).collect();
    assert_eq!(unique_gates.len(), gates.len());
    for case in cases {
        require_keys(case, &["fn", "args", "expected"]);
        let name = case["fn"].as_str().unwrap();
        assert_eq!(
            oracle(name, case["args"].as_array().unwrap()),
            case["expected"],
            "{case}"
        );
    }
}

#[test]
fn checked_manifest_and_all_ledger_vectors() {
    validate(&contract());
}

#[test]
fn exhaustive_small_alignment_oracle() {
    for cursor in 0..24 {
        for count in 0..12 {
            for align in [0, 1, 2, 3, 4, 8, 16] {
                for limit in [0, 8, 16, 24] {
                    let got = arena_end_offset(cursor, count, align, limit);
                    assert!(got == -1 || (cursor <= got && got <= limit));
                    if count != 0 && got >= 0 {
                        assert_eq!((got - count) % align, 0);
                    }
                }
            }
        }
    }
}

#[test]
fn retirement_denied_for_every_outstanding_lease() {
    let permitted = json!([true, true, 0, 0, 0, 0, 0]);
    assert!(arena_can_free(permitted.as_array().unwrap()));
    for index in 0..7 {
        let mut denied = permitted.clone();
        denied[index] = if index < 2 { json!(false) } else { json!(1) };
        assert!(!arena_can_free(denied.as_array().unwrap()));
    }
}

#[test]
fn forged_guest_evidence_and_mutation_fail() {
    let original = contract();
    let mutations: [fn(&mut Value); 8] = [
        |v| v["evidence"]["guest_executed"] = json!(true),
        |v| v["evidence"]["backend_results"]["llvm"] = json!("PASS"),
        |v| v["source_paths"][0]["bytes"] = json!(1),
        |v| v["source_paths"][0]["path"] = json!("../../secret.atto"),
        |v| v["scope"]["byte_identical_across_compilers_required"] = json!(true),
        |v| v["cases"][0]["expected"] = json!(0),
        |v| {
            v["cases"].as_array_mut().unwrap().pop();
        },
        |v| v["status"] = json!("PASS"),
    ];
    for mutate in mutations {
        let mut invalid = original.clone();
        mutate(&mut invalid);
        assert!(std::panic::catch_unwind(|| validate(&invalid)).is_err());
    }
}
