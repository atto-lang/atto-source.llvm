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


#[test]
fn angle_and_optional_mtd_free_headers_execute_real_wasm_guests() {
    use std::io::Write;
    use std::process::{Command, Stdio};
    let script = r#"
      const fs = require('node:fs');
      (async () => {
        const deny = () => { throw Error('unexpected host import'); };
        const {instance} = await WebAssembly.instantiate(fs.readFileSync(0), {
          atto: {print_i64:deny,print_bool:deny,print_str:deny,print_newline:deny,
                 actor_spawn:deny,actor_send:deny}
        });
        if (instance.exports.main() !== 42n) throw Error('wrong guest main result');
        if (instance.exports.panic_code && instance.exports.panic_code.value !== 0)
          throw Error('guest panic');
      })().catch(e => {console.error(e); process.exitCode=1;});
    "#;
    for prefix in ["", "mtd "] {
        for result in ["int <-", "int •", "<int>", "<int> <-", "<int> •"] {
            let source = format!("pub {prefix}{result} main() {{ return 42; }}");
            let bytes = compile(&source).unwrap_or_else(|e| panic!("{source}: {e}"));
            assert!(bytes.starts_with(b"\0asm"));
            let mut child = Command::new("node").arg("-e").arg(script)
                .stdin(Stdio::piped()).stdout(Stdio::piped()).stderr(Stdio::piped())
                .spawn().expect("Node required for real guest execution");
            child.stdin.take().unwrap().write_all(&bytes).unwrap();
            let out = child.wait_with_output().unwrap();
            assert!(out.status.success(), "{source}: {}", String::from_utf8_lossy(&out.stderr));
        }
    }
}
#[test]
fn angle_free_headers_fail_closed_on_mixed_markers_and_duplicate_annotations() {
    for source in [
        "pub <int> <- • main() { return 42; }",
        "pub <int> • <- main() { return 42; }",
        "pub <int> <- <- main() { return 42; }",
        "pub <int> main(): int { return 42; }",
        "pub mtd <int> main() -> int { return 42; }",
        "pub <> main() { return 42; }",
        "pub <int,string> main() { return 42; }",
        "pub <int> main() {}",
        "pub <int> main();",
        "int <- foo() { return 1; } <int> • foo() { return 2; } pub fnc main(): int { return foo(); }",
    ] {
        assert!(compile(source).is_err(), "unexpected executable artifact: {source}");
    }
}
