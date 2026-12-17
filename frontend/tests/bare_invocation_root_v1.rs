//! Actual compiler emission differential, not a native C++ LLVM claim.
use atto_compiler::compile;

fn direct(body: &str) -> String {
    format!("fnc add(int a, int b): int {{ return a+b; }} pub fnc main(): int {{ {body} }}")
}
#[test]
fn literal_led_direct_calls_match_ordinary_guest_bytes() {
    let expected = compile(&direct("return add(40,2);")).unwrap();
    for body in ["return add 40,2;", "return add\n40,\n2;", "return (add 40,2);"] {
        assert_eq!(compile(&direct(body)).unwrap(), expected, "{body}");
    }
    let expected = compile(&direct("const n = add(40,2); return n;")).unwrap();
    assert_eq!(compile(&direct("const n = add 40,2; return n;")).unwrap(), expected);
}

#[test]
fn bare_terminator_and_argument_boundaries() {
    for body in ["return add 40,2", "return add 40,2\nreturn 0;",
                 "return add 40,,2;", "return add 40,2,3;",
                 "return add(add 40,2,0);"] {
        assert!(compile(&direct(body)).is_err(), "{body}");
    }
    let expected = compile(&direct("return add(40,2)+1;")).unwrap();
    assert_eq!(compile(&direct("return (add 40,2)+1;")).unwrap(), expected);
}
#[test]
fn nominal_member_resolves_identically_to_parenthesized_call() {
    let src = |body: &str| format!(
        "define class Calculator as pub mtd call(int n): int {{ return n+1; }} end pub fnc main(): int {{ val c = new Calculator(); {body} }}");
    let expected = compile(&src("return c.call(41);")).unwrap();
    assert_eq!(compile(&src("return c.call 41;")).unwrap(), expected);
    assert!(compile(&src("return c.call 41")).is_err());
}
