//! Scoped LLVM frontend ADT qualification: emits browser Wasm, not native ELF.
use atto_compiler::{compile, check, lexer, parser::Parser};
#[test]
fn bare_adt_typed_and_discard_compile_to_wasm() {
    for source in [
        r#"fnc get(): Option<int> { return Some(42); } pub fnc main(): int { return match<int> get() over Some(n) -> n, None -> 0 end; }"#,
        r#"fnc get(): Option<int> { return Some(42); } pub fnc main(): int { return match<int> get() over Some() -> 42, None -> 0 end; }"#,
        r#"fnc get(): Option<int> { return Some(42); } pub fnc main(): int { return match get() over Some(_) -> 42, None -> 0 end; }"#,
        r#"fnc get(): Option<int> { return Some(42); } pub fnc main(): int { return match get() over Some(n) when n > 100 -> 0, Some(n) when n eq 42 -> n, Some() -> 1, None -> 0 end; }"#,
    ] {
        let bytes=compile(source).unwrap_or_else(|e| panic!("{source}: {e}"));
        assert!(bytes.starts_with(b"\0asm\x01\0\0\0"));
    }
}
#[test]
fn reject_invalid_adt_patterns() {
    for (source, expected) in [
        (r#"fnc get(): Option<int> { return Some(42); } pub fnc main(): int { return match get() over Some() -> n, None -> 0 end; }"#, "E_UNBOUND"),
        (r#"fnc get(): Option<int> { return Some(42); } pub fnc main(): int { return match get() over Some() -> 42, None() -> 0 end; }"#, "E_ARITY"),
        (r#"fnc get(): Option<int> { return Some(42); } pub fnc main(): int { return match get() over Some(n) when n > 0 -> n, None -> 0 end; }"#, "E_MATCH"),
    ] {
        let err=compile(source).expect_err("invalid ADT must not emit Wasm");
        assert_eq!(err.code,expected,"{source}: {err}");
    }
}
#[test]
fn discard_and_guarded_binder_keep_checked_ir_projection_inside_candidate() {
    use atto_compiler::check::{TStmt,TExpr,TE};
    let source=r#"fnc get(): Option<int> { return Some(42); } pub fnc main(): int { return match get() over Some(n) when n > 100 -> 0, Some(n) when n eq 42 -> n, Some() -> 1, None -> 0 end; }"#;
    let ast=Parser::new(lexer::lex(source).unwrap()).parse_program().unwrap();
    let checked=check::check(&ast).unwrap();
    let main=&checked.funcs[checked.main as usize];
    let dispatch=main.body.iter().find_map(|s| match s {TStmt::Block(body)=>Some(body),_=>None}).expect("dispatch");
    assert_eq!(dispatch.len(),7);
    for (i,candidate) in dispatch[2..6].iter().enumerate() {
        let TStmt::If(branches,None)=candidate else {panic!("conditional candidate");};
        assert_eq!(branches.len(),1);
        assert_eq!(matches!(branches[0].1.first(),Some(TStmt::Set(_,TE{e:TExpr::AdtPayload(_),..}))),i<2);
    }
}
