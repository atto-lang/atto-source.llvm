//! `int / int` is a `float` (atto-spec decisions/2026-12-31-int-division.md);
//! `Integer.div_trunc(a, b)` is the whole-number form. Every positive case
//! executes the compiled Wasm.
use atto_compiler::compile;
use std::{io::Write, process::{Command, Stdio}};

const RUN: &str = r#"
const bytes = require('node:fs').readFileSync(0);
let out = '';
const atto = {
  print_i64: v => { out += v; },
  print_f64: v => { out += Object.is(v, -0) ? '-0' : v; },
  print_bool: v => { out += v !== 0; },
  print_newline: () => { out += '\n'; },
};
const { exports } = new WebAssembly.Instance(new WebAssembly.Module(bytes), { atto });
exports.main();
process.stdout.write(out);
"#;

fn run(source: &str) -> String {
    let wasm = compile(source).unwrap_or_else(|e| panic!("{source}: {e}"));
    let mut child = Command::new("node").args(["-e", RUN])
        .stdin(Stdio::piped()).stdout(Stdio::piped()).stderr(Stdio::piped())
        .spawn().expect("Node required");
    child.stdin.take().unwrap().write_all(&wasm).unwrap();
    let out = child.wait_with_output().unwrap();
    assert!(out.status.success(), "{source}: {}", String::from_utf8_lossy(&out.stderr));
    String::from_utf8(out.stdout).unwrap()
}

fn prints(exprs: &[&str]) -> Vec<String> {
    let body: String = exprs.iter().map(|e| format!("stdio.println({e}); ")).collect();
    run(&format!("fnc id(int n): int {{ return n; }}\npub fnc main(): int {{ {body}return 0; }}"))
        .lines().map(String::from).collect()
}

fn rejected(body: &str) -> String {
    let source = format!("fnc id(int n): int {{ return n; }}\npub fnc main(): int {{ {body} }}");
    match compile(&source) {
        Ok(_) => panic!("accepted: {body}"),
        Err(e) => e.to_string(),
    }
}

const MIN: &str = "(-9223372036854775807 - 1)";

#[test]
fn slash_on_two_ints_is_ieee_division() {
    let cases = [
        ("5 / 2", "2.5"), ("-5 / 2", "-2.5"), ("4 / 2", "2"), ("id(1) / id(4)", "0.25"),
        ("1 / 0", "Infinity"), ("-1 / 0", "-Infinity"), ("0 / 0", "NaN"), ("0 / -1", "-0"),
        ("id(7) / id(0)", "Infinity"),
        // Each operand rounds to the nearest binary64 first.
        ("9007199254740993 / 1", "9007199254740992"),
        ("7 / 2 / 2", "1.75"), ("1 + 1 / 2", "1.5"), ("1 / 2.0", "0.5"), ("1.0 / 2", "0.5"),
        ("1 > 1 / 2", "true"), ("3 / 2 > 1", "true"),
    ];
    let exprs: Vec<_> = cases.iter().map(|c| c.0).collect();
    let expected: Vec<_> = cases.iter().map(|c| c.1).collect();
    assert_eq!(prints(&exprs), expected);
    assert_eq!(prints(&[&format!("{MIN} / -1")]), ["9223372036854776000"]);
}

#[test]
fn div_trunc_truncates_toward_zero_and_returns_int() {
    let cases = [
        ("Integer.div_trunc(5, 2)", "2"), ("Integer.div_trunc(-5, 2)", "-2"),
        ("Integer.div_trunc(5, -2)", "-2"), ("Integer.div_trunc(-5, -2)", "2"),
        ("Integer.div_trunc(id(9007199254740993), 1)", "9007199254740993"),
        ("Integer.div_trunc(Integer.div_trunc(100, 7), 3) * 2 + 1", "9"),
        ("Integer.div_trunc(id(1) + 6, 2) - 1", "2"),
    ];
    let exprs: Vec<_> = cases.iter().map(|c| c.0).collect();
    let expected: Vec<_> = cases.iter().map(|c| c.1).collect();
    assert_eq!(prints(&exprs), expected);
}

#[test]
fn a_float_quotient_never_becomes_an_int() {
    for body in ["val int n = 4 / 2; return n;", "return 4 / 2;", "return id(4 / 2);",
                 "let int n = 1; set n <- n / 2; return n;"] {
        let e = rejected(body);
        assert!(e.contains("float"), "{body}: {e}");
    }
}

#[test]
fn div_trunc_rejects_what_it_cannot_prove_safe() {
    for body in ["return Integer.div_trunc(1, 0);", "return Integer.div_trunc(1, id(1));"] {
        let e = rejected(body);
        assert!(e.contains("E_UNSUPPORTED") && e.contains("nonzero divisor"), "{body}: {e}");
    }
    let e = rejected(&format!("return Integer.div_trunc({MIN}, -1);"));
    assert!(e.contains("E_UNSUPPORTED"), "{e}");
    for (body, code) in [
        ("return Integer.div_trunc(1);", "E_ARITY"), ("return Integer.div_trunc(1, 2, 3);", "E_ARITY"),
        ("return Integer.div_trunc(1.0, 2);", "E_TYPE"), ("return Integer.div_trunc(1, true);", "E_TYPE"),
        ("return Integer.div_floor(1, 2);", "E_UNSUPPORTED"),
    ] {
        let e = rejected(body);
        assert!(e.contains(code), "{body}: {e}");
    }
}
