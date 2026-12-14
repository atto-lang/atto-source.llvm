//! Canonical brace-delimited imperative conditionals.
use atto_compiler::compile;

#[test]
fn braced_statement_does_not_consume_enclosing_keyword_fi() {
    for source in [
        "pub fnc main(): int { if false { return 1; } if true { return 42; } return 0; }",
        "pub fnc main(): int { if true then if true { return 42; } fi return 0; }",
        "pub fnc main(): int { if true { if true then return 42; else return 1; fi } return 0; }",
        "pub fnc main(): int { if false { return 1; } elif true { return 42; } else { return 0; } }",
        "pub fnc main(): int { if false { return 1; } else if true { return 42; } else { return 0; } }",
    ] {
        let bytes = compile(source).unwrap_or_else(|e| panic!("{source}: {e:?}"));
        assert!(bytes.starts_with(b"\0asm\x01\0\0\0"));
    }
}

#[test]
fn delimiter_forms_are_not_interchangeable() {
    for source in [
        "pub fnc main(): int { if true { return 42; } fi return 0; }",
        "pub fnc main(): int { if true then if true { return 42; } return 0; }",
        "pub fnc main(): int { if true { return 42; } else return 0; }",
        "pub fnc main(): int { if 1 { return 42; } return 0; }",
    ] {
        assert!(compile(source).is_err(), "accepted invalid source: {source}");
    }
}
