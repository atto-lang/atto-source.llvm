use super::Harness;

// The CI job builds this driver with plain rustc and runs it from the root.
const ROOT: &str = match option_env!("CARGO_MANIFEST_DIR") {
    Some(dir) => dir,
    None => ".",
};

pub fn run(h: &mut Harness) {
    // Real Atto source -> LLVM IR -> Clang -> native guest, not a Rust model.
    h.positive("functional_pipe_blocks",
        r#"pub fnc double(int x): int { return x * 2; }
pub fnc increment(int x): int { return x + 1; }
pub fnc main(): int {
    val a = 20 |> double |> increment;
    val b = double <| 21;
    return a + b;
}"#, &[], 83, false, None);

    h.positive("functional_pipe_nested_right_associative",
        r#"fnc double(int x): int { return x * 2; }
fnc increment(int x): int { return x + 1; }
pub fnc main(): int { return double <| increment <| 20; }"#,
        &[], 42, false, None);

    h.positive("functional_pipe_grouped_mixed_direction",
        r#"fnc double(int x): int { return x * 2; }
fnc increment(int x): int { return x + 1; }
pub fnc main(): int { return double <| (20 |> increment); }"#,
        &[], 42, false, None);

    // Do not emit LLVM IR for invalid type, malformed expression or
    // unparenthesized mixed direction: no source-to-host fallback.
    h.negative("functional_pipe_wrong_return",
        r#"fnc double(int x): int { return true; }
pub fnc main(): int { return double(21); }"#, &[], None);
    h.negative("functional_pipe_inline_arrow_body",
        r#"fnc double(int x): int -> x * 2;
pub fnc main(): int { return double(21); }"#, &[], None);
    h.negative("functional_pipe_wrong_callee",
        r#"pub fnc main(): int { return 21 <| 42; }"#, &[], None);
    h.negative("functional_pipe_ungrouped_mixed",
        r#"fnc double(int x): int { return x * 2; }
pub fnc main(): int { return 20 |> double <| 21; }"#, &[], None);
    h.negative("functional_pipe_ungrouped_reverse_then_forward",
        r#"fnc double(int x): int { return x * 2; }
fnc increment(int x): int { return x + 1; }
pub fnc main(): int { return double <| 20 |> increment; }"#, &[], None);


    // Cross-compiler supplemental edges: native LLVM IR, not host-simulated
    // pipelines. Sources follow atto-spec#121, written with braced bodies:
    // the Java parser has no `: int -> expression;` callable body.
    for (name, expected_exit, sha) in [
        ("two-argument-61", 61,
         "7abf7165640a5f1bd155d5a45cd45f04f7e61549"),
        ("preapplied-grouped-42", 42,
         "1886633de7c18a002482b63c56a3cd7127339073"),
    ] {
        let source_file = std::path::PathBuf::from(ROOT)
            .join("tests/fixtures/spec-functional-pipelines-edge")
            .join(format!("{name}.atto"));
        let observed = std::process::Command::new("git")
            .arg("hash-object").arg(&source_file)
            .output().expect("hash canonical Atto source");
        assert!(observed.status.success(), "git hash-object failed for {name}");
        assert_eq!(String::from_utf8(observed.stdout).unwrap().trim(), sha,
            "canonical Atto edge source drift: {name}");
        let source = std::fs::read_to_string(&source_file)
            .expect("read canonical Atto edge source");
        h.positive(&format!("functional_pipe_edge_{name}"),
            &source, &[], expected_exit, false, None);
    }

    // The remaining five spec edge files are checked against their exact
    // Git source blobs. LLVM/native must observe i64::MIN through the
    // compiler-emitted full-width guest function, not OS exit truncation.
    for (name, sha, kind) in [
        ("signed-i64-min", "8a7b96abbf5983d091147f31f17c9d42222aebe5", "full"),
        ("checked-overflow", "8ce6e8aec2d6f45b9da55aacbee6daf2a2dab73c", "overflow"),
        ("reject-i64-positive-overflow", "95b6d12ded87e6c1f22a591eb9b1c5a01f2ea43a", "range"),
        ("reject-i64-negative-underflow", "22f73df577b134c158297aecc0925bacd8d7e997", "range"),
        ("reject-reserved-unsafe", "b43f408b3778bd065a5ee400ce58e51d379eeacf", "reserved"),
    ] {
        let file=std::path::PathBuf::from(ROOT)
            .join("tests/fixtures/spec-functional-pipelines-edge")
            .join(format!("{name}.atto"));
        let sha_out=std::process::Command::new("git")
            .arg("hash-object").arg(&file).output()
            .expect("git hash-object canonical signed i64 fixture");
        assert!(sha_out.status.success(), "{name}: source SHA check failed");
        assert_eq!(String::from_utf8(sha_out.stdout).unwrap().trim(), sha,
            "{name}: source drift from atto-spec");
        let source=std::fs::read_to_string(&file)
            .expect("read independent Atto spec edge file");
        match kind {
            "full" => h.positive_full_i64(
                "functional_edge_signed_min", &source, "-9223372036854775808"),
            "overflow" => h.runtime_checked_overflow(
                "functional_edge_checked_overflow", &source),
            "range" => h.negative(
                &format!("functional_edge_{name}"), &source, &[], Some("integer literal overflows signed 64-bit")),
            "reserved" => h.negative(
                "functional_edge_reserved_authority", &source, &[], None),
            _ => unreachable!("all edge cases explicitly classified"),
        }
    }

    // `unsafe` is reserved. The other words stay ordinary function names, as
    // in the Java parser.
    h.negative("functional_edge_reserved_unsafe",
        "fnc unsafe(int x): int { return x; }\npub fnc main(): int { return 42 |> unsafe; }",
        &[], None);
    for name in ["sync", "task", "pipe", "rpipe"] {
        let source = format!(
            "fnc {name}(int x): int {{ return x; }}\npub fnc main(): int {{ return 42 |> {name}; }}"
        );
        h.positive(&format!("functional_edge_name_{name}"), &source, &[], 42, false, None);
    }
}
