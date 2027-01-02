use atto_compiler::{ast::Type, check, lexer, parser::Parser};

fn parse(source: &str) -> atto_compiler::ast::Program {
    Parser::new(lexer::lex(source).unwrap()).parse_program().unwrap()
}

#[test]
fn independent_formal_metadata_and_integrated_abi() {
    for form in ["Option<int> x?", "x?: Option<int>"] {
        let p = parse(&format!("fnc f({form}): int {{ return 42; }} pub fnc main(): int {{ return 42; }}"));
        let q = &p.funcs[0].params[0];
        assert!(q.omittable && !q.exclusive && !q.mutable);
        assert_eq!(q.ty, Type::OptionInt);
        assert!(check::check(&p).is_ok());
    }
    let mut p = parse("fnc f(int x): int { return x; } pub fnc main(): int { return 42; }");
    p.funcs[0].params[0].omittable = true;
    assert_eq!(check::check(&p).err().unwrap().code, "E_OMITTABLE_DEFAULT");
    p.funcs[0].params[0].omittable = false;
    p.funcs[0].params[0].exclusive = true;
    assert_eq!(check::check(&p).err().unwrap().code, "E_COPY_UNPROVEN");
}

#[test]
fn omission_never_grants_mutability_or_exclusive_authority() {
    for form in ["int x?", "mut Option<int> x?", "Option<int> mut x?"] {
        let source = format!("fnc f({form}): int {{ return 42; }}");
        let err = Parser::new(lexer::lex(&source).unwrap()).parse_program().err().unwrap();
        assert_eq!(err.code, "E_OMITTABLE_DEFAULT");
    }
}

#[test]
fn exclusive_authority_cannot_be_shared_by_overloads() {
    let decl = "define class Scores as pub let int n = 20; end\n";
    let mutator = "fnc adjust(mut Scores s): void { s.n = 22; }\n";
    let same_arity = "fnc adjust(int x): int { return x; }\n";
    let main = "pub fnc main(): int { return 42; }";
    for pair in [
        format!("{mutator}{same_arity}"),
        format!("{same_arity}{mutator}"),
    ] {
        let p = parse(&format!("{decl}{pair}{main}"));
        let err = check::check(&p).err().unwrap();
        assert_eq!(err.code, "E_COPY_UNPROVEN");
        assert!(err.message.contains("unambiguous declaration"));
    }
    let different_arity = "fnc adjust(int x, int y): int { return x+y; }\n";
    let p = parse(&format!("{decl}{mutator}{different_arity}{main}"));
    assert!(check::check(&p).is_ok());
    let separate = "fnc other(int x): int { return x; }\n";
    let p = parse(&format!("{decl}{mutator}{separate}{main}"));
    assert!(check::check(&p).is_ok());
}

#[test]
fn selected_callable_identity_preserves_authority_under_reordering() {
    let defs = "define class Scores as pub let int n = 20; end\ndefine class Person as pub let mut Scores scores = new Scores(); end\n";
    let exclusive = "fnc adjust(mut Scores s): void { s.n = 22; }\n";
    let ordinary = "fnc adjust(int x, int y): int { return x+y; }\n";
    let body = "pub fnc main(): int { let mut Person a = new Person(); let mut Person b = copy! a; b.scores = new Scores(); adjust(borrow! b.scores); return adjust(a.scores.n,b.scores.n); }";
    for pair in [format!("{exclusive}{ordinary}"), format!("{ordinary}{exclusive}")] {
        let source = format!("{defs}{pair}{body}");
        let bytes = atto_compiler::compile(&source).expect("resolved exclusive and ordinary calls");
        assert_eq!(&bytes[..8], b"\0asm\x01\0\0\0");
        assert_eq!(atto_compiler::compile(&source).unwrap(), bytes);
        let shared = source.replace("b.scores = new Scores(); ", "");
        assert_eq!(atto_compiler::compile(&shared).unwrap_err().code, "E_COPY_READONLY");
        let missing = source.replace("adjust(borrow! b.scores)", "adjust(b.scores)");
        assert_eq!(atto_compiler::compile(&missing).unwrap_err().code, "E_BORROW");
        let old = source.replace("adjust(borrow! b.scores)", "adjust(mut b.scores)");
        assert_eq!(atto_compiler::compile(&old).unwrap_err().code, "E_CALLSITE_MUT_REQUIRES_BORROW");
        let long = source.replace("adjust(borrow! b.scores)", "adjust(borrow! mut b.scores)");
        assert_eq!(atto_compiler::compile(&long).unwrap(), bytes);
        let wrong = source.replace("adjust(a.scores.n,b.scores.n)", "adjust(borrow! a.scores.n,b.scores.n)");
        assert!(atto_compiler::compile(&wrong).is_err());
    }
}
