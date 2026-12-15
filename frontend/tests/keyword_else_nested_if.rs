use atto_compiler::compile;

#[test]
fn keyword_else_nested_if_has_its_own_fi() {
    for source in [
        "pub fnc main(): int { if false then return 1; else\n if true then return 42; fi\n fi return 2; }",
        "pub fnc main(): int { if false then return 1; else if true then return 42; fi return 2; }",
        "pub fnc main(): int { if false then return 1; elif true then return 42; fi return 2; }",
        "pub fnc main(): int { if false { return 1; } else if true { return 42; } return 2; }",
    ] {
        let wasm = compile(source).unwrap_or_else(|e| panic!("{source}: {}", e.render()));
        assert!(wasm.starts_with(b"\0asm"));
    }
}

#[test]
fn missing_outer_fi_is_rejected() {
    let source = "pub fnc main(): int { if false then return 1; else\n if true then return 42; fi }";
    let error = compile(source).expect_err("nested if cannot consume the outer fi");
    assert!(error.render().contains("fi"), "{}", error.render());
}

#[test]
fn braced_child_preserves_keyword_outer_else() {
    let source = "pub fnc main(): int { if true then if false { return 1; } else return 42; fi return 2; }";
    assert!(compile(source).unwrap_or_else(|e| panic!("{}", e.render())).starts_with(b"\0asm"));
}

#[test]
fn braced_arms_close_at_brace_and_preserve_enclosing_keyword_fi() {
    for source in [
        "pub fnc main(): int { if true { return 42; } return 1; }",
        "pub fnc main(): int { if false { return 1; } else { return 42; } }",
        "pub fnc main(): int { if false { return 1; } elif true { return 42; } else { return 2; } }",
        "pub fnc main(): int { if true { if true { return 42; } } return 1; }",
        "pub fnc main(): int { if true then if true { return 42; } fi return 1; }",
        "pub fnc main(): int { if true { if true then return 42; fi } return 1; }",
        "pub fnc main(): int { if true then if false { return 1; } else return 42; fi return 2; }",
    ] {
        let wasm = compile(source).unwrap_or_else(|e| panic!("{source}: {}", e.render()));
        assert!(wasm.starts_with(b"\0asm"));
    }
}

#[test]
fn invalid_delimiter_or_predicate_still_rejected() {
    for source in [
        "pub fnc main(): int { if true { return 42; } fi return 1; }",
        "pub fnc main(): int { if true then return 42; }",
        "pub fnc main(): int { if true { return 42; ",
        "pub fnc main(): int { if 1 { return 42; } return 1; }",
        "pub fnc main(): int { if true then if true { return 42; } return 1; }",
    ] {
        assert!(compile(source).is_err(), "unexpectedly accepted: {source}");
    }
}
