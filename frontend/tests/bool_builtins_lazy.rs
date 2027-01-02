//! `And(a, b)` stops at the first false and `Or(a, b)` at the first true;
//! `Xor(a, b)` always runs both (atto-spec CANONICAL_BOOLEAN_OPERATORS_V1).
//! Every positive case executes the compiled Wasm and checks effect order.
use atto_compiler::{compile, compile_contextual_native_c};
use std::{io::Write, process::{Command, Stdio}};

const RUN: &str = r#"
const bytes = require('node:fs').readFileSync(0);
let out = '';
const atto = {
  print_i64: v => { out += v; },
  print_bool: v => { out += v !== 0; },
  print_newline: () => { out += '\n'; },
};
const { exports } = new WebAssembly.Instance(new WebAssembly.Module(bytes), { atto });
let end;
try { end = 'return ' + exports.main(); } catch (e) {
  if (!(e instanceof WebAssembly.RuntimeError)) throw e;
  end = 'trap';
}
process.stdout.write(out + end);
"#;

const SAY: &str = "fnc say(int id, bool v): bool { stdio.println(id); return v; }\n";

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

fn prints(expr: &str) -> String {
    run(&format!("{SAY}pub fnc main(): int {{ stdio.println({expr}); return 0; }}"))
}

#[test]
fn truth_tables_and_effect_order() {
    for a in [false, true] {
        for b in [false, true] {
            for (name, value, both) in [
                ("And", a && b, a),
                ("Or", a || b, !a),
                ("Xor", a ^ b, true),
            ] {
                let call = format!("{name}(say(1, {a}), say(2, {b}))");
                let effects = if both { "1\n2\n" } else { "1\n" };
                assert_eq!(prints(&call), format!("{effects}{value}\nreturn 0"), "{call}");
            }
        }
    }
}

#[test]
fn calls_match_the_infix_operators() {
    for (call, infix) in [
        ("And(say(1, false), say(2, true))", "say(1, false) && say(2, true)"),
        ("Or(say(1, true), say(2, false))", "say(1, true) || say(2, false)"),
        ("Or(And(say(1, false), say(2, true)), say(3, true))",
         "(say(1, false) && say(2, true)) || say(3, true)"),
        ("And(Or(say(1, true), say(2, true)), And(say(3, false), say(4, true)))",
         "(say(1, true) || say(2, true)) && (say(3, false) && say(4, true))"),
    ] {
        assert_eq!(prints(call), prints(infix), "{call}");
    }
    assert_eq!(prints("Xor(And(say(1, false), say(2, true)), Or(say(3, true), say(4, true)))"),
        "1\n3\ntrue\nreturn 0");
}

#[test]
fn conditions_and_statements_skip_too() {
    assert_eq!(run(&format!("{SAY}pub fnc main(): int {{
        if And(say(1, false), say(2, true)) {{ stdio.println(9); }}
        val bool b = Or(say(3, true), say(4, true));
        return b ? 42 : 0; }}")), "1\n3\nreturn 42");
}

#[test]
fn skipped_operand_cannot_overflow_but_a_reached_one_does() {
    let with = |expr: &str| run(&format!("fnc grow(int n): bool {{ return n + 1 > 0; }}
        pub fnc main(): int {{ let int n = 9223372036854775807; return {expr} ? 1 : 0; }}"));
    for operand in ["grow(n)", "n + 1 > 0"] {
        assert_eq!(with(&format!("And(n < 0, {operand})")), "return 0");
        assert_eq!(with(&format!("Or(n > 0, {operand})")), "return 1");
        assert_eq!(with(&format!("And(n > 0, {operand})")), "trap");
        assert_eq!(with(&format!("Or(n < 0, {operand})")), "trap");
        assert_eq!(with(&format!("Xor(n < 0, {operand})")), "trap");
        assert_eq!(with(&format!("Xor(n > 0, {operand})")), "trap");
    }
}

#[test]
fn skipped_operands_are_still_checked() {
    for (expr, code) in [
        ("And(false, 1)", "E_TYPE"), ("Or(true, 1)", "E_TYPE"), ("Xor(true, 1)", "E_TYPE"),
        ("And(1, false)", "E_TYPE"), ("Or(1, true)", "E_TYPE"),
        ("And(false, 1 + true == 2)", "E_TYPE"),
        ("And(false, missing)", ""), ("Or(true, missing(1))", ""),
        ("And(false)", "E_ARITY"), ("Or(true, true, true)", "E_ARITY"),
    ] {
        let source = format!("pub fnc main(): int {{ stdio.println({expr}); return 0; }}");
        let error = compile(&source).expect_err(expr);
        assert!(error.code.contains(code), "{expr}: {error}");
    }
}

#[test]
fn native_c_lane_uses_the_conditional_operator() {
    let emit = |expr: &str| compile_contextual_native_c(&format!(
        "define class Scale as pub static fnc apply::(int factor, int offset)(int value) -> int \
         {{ return factor * value + offset; }} end \
         fnc main() -> int {{ let n = 7; const x = Scale::(5, 7); return {expr} ? x.apply(n) : 0; }}"))
        .unwrap_or_else(|e| panic!("{expr}: {e}"));
    for (call, ternary) in [
        ("And(n > 0, n + 1 > 0)", "(n > 0 ? n + 1 > 0 : false)"),
        ("Or(n > 0, n + 1 > 0)", "(n > 0 ? true : n + 1 > 0)"),
    ] {
        assert_eq!(emit(call), emit(ternary), "{call}");
    }
}
