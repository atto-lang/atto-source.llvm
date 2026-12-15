use atto_compiler::{compile, lexer::lex, parser::Parser};
#[test]
fn scalar_aliases_match_existing_guest_and_warning() {
    let src=|decl:&str| format!("fnc pick(int n): int {{ {decl} return x; }} pub fnc main(): int {{ return pick(42); }}");
    let expected=compile(&src("const x = n;")).unwrap();
    for d in ["@x=n;", "@ x=n;", "@ x:int=n;", "@ int x=n;", "int @x=n;", "const mut x=n;", "@mut x=n;", "@ mut x=n;", "val x=n;", "val mut x=n;"] {
        let source=src(d);
        let mut parser=Parser::new(lex(&source).unwrap());
        parser.parse_program().unwrap();
        assert_eq!(parser.warnings().len(),usize::from(d.starts_with("val mut")));
        assert_eq!(compile(&source).unwrap(),expected,"{d}");
    }
}
#[test]
fn fixed_root_and_declaration_context_reject() {
    for body in ["@x=1; x=42; return x;", "@mut x=1; @x=42; return x;", "const @x=42; return x;", "@x=42; return @x;", "@x; return 42;", "val mut mut x=42; return x;"] {
        assert!(compile(&format!("pub fnc main(): int {{ {body} }}")).is_err(),"{body}");
    }
}
