use atto_compiler::{compile, lexer::{lex, Tok}, parser::Parser};

#[test]
fn equivalent_return_first_scalar_headers_compile_to_guest_wasm() {
    for header in [
        "int <- main()", "int• main()",
        "fnc int <- main()", "fnc int • main()",
        "pub fnc int • main()",
    ] {
        for body in [
            "{ return 42; }",
            "begin return 42; end",
            "return 42; end",
            "begin\n return 42;\nend.",
        ] {
            let source = format!("{header} {body}");
            let program = Parser::new(lex(&source).expect("lex")).parse_program()
                .expect(&source);
            assert_eq!(program.funcs.len(), 1, "{source}");
            assert_eq!(program.funcs[0].name, "main");
            assert_eq!(program.funcs[0].ret.name(), "int");
            let guest = compile(&source).expect(&source);
            assert!(guest.starts_with(b"\0asm"), "{source}");
        }
    }
}

#[test]
fn return_first_rejects_lookalikes_split_arrow_and_duplicate_return() {
    for source in [
        "int · main() { return 42; }",
        "int ∙ main() { return 42; }",
        "int < - main() { return 42; }",
        "int• main() -> int { return 42; }",
        "int <- main(): int { return 42; }",
        "int • main() begin return 42;",
        "int • main() { return 42;",
    ] {
        assert!(compile(source).is_err(), "must reject {source}");
    }
}

#[test]
fn return_first_does_not_steal_less_than_and_unary_minus() {
    let toks = lex("fnc main(): bool { return 1<-2; }").expect("lex");
    assert!(toks.windows(3).any(|w|
        w[0].tok == Tok::Int(Some(1))
            && w[1].tok == Tok::Lt
            && w[2].tok == Tok::Minus));
}

#[test]
fn return_first_marker_is_not_an_overload_discriminator() {
    let source = "int <- compute(int x) { return x; }\n\
                  int • compute(int x) { return x; }\n\
                  pub fnc main(): int { return compute(42); }\n";
    assert!(compile(source).is_err(),
        "duplicate return-first signature must fail before Wasm artifact emission");
}

#[test]
fn angle_bracket_return_uses_same_type_and_emits_wasm() {
    let prefix = "fnc <int> double(int x) { return x * 2; }\npub fnc main(): int { return double(21); }";
    let suffix = "fnc double(int x): int { return x * 2; }\npub fnc main(): int { return double(21); }";
    let a = Parser::new(lex(prefix).unwrap()).parse_program().unwrap();
    let b = Parser::new(lex(suffix).unwrap()).parse_program().unwrap();
    assert_eq!(a.funcs[0].ret, b.funcs[0].ret);
    assert_eq!(a.funcs[0].params[0].ty, b.funcs[0].params[0].ty);
    atto_compiler::target_syntax::parse_target_declarations(&lex(prefix).unwrap()).unwrap();
    for source in [prefix, suffix] {
        assert!(compile(source).unwrap().starts_with(b"\0asm"));
    }
}

#[test]
fn angle_bracket_return_nested_and_invalid_headers() {
    let source = "fnc <Option<Result<int,string>>> nested() { return None; }\npub fnc main(): int { return 42; }";
    let p = Parser::new(lex(source).unwrap()).parse_program().unwrap();
    assert_eq!(p.funcs[0].ret, atto_compiler::ast::Type::OptionResultIntStr);
    for decl in [
        "fnc <int> f(): int { return 1; }",
        "fnc <int> f() {}",
        "fnc <> f() { return 1; }",
        "fnc <int f() { return 1; }",
        "fnc <int,string> f() { return 1; }",
        "fnc <Missing> f() { return 1; }",
    ] {
        let src = format!("{decl}\npub fnc main(): int {{ return 0; }}");
        assert!(compile(&src).is_err(), "{decl}");
    }
}
