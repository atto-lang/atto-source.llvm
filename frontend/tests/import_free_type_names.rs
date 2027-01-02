//! Import-free type names (atto-spec `automatic-prelude-v1`) in the browser front end.
use atto_compiler::{compile, lexer};

fn tokens(source: &str) -> Vec<lexer::Tok> {
    lexer::lex(source).unwrap().into_iter().map(|token| token.tok).collect()
}

#[test]
fn every_spelling_reads_as_the_same_type() {
    for (names, canonical) in [
        (&["i64", "int64"][..], "int"),
        (&["int8"], "i8"),
        (&["int16"], "i16"),
        (&["int32"], "i32"),
        (&["uint8"], "u8"),
        (&["uint16"], "u16"),
        (&["uint32"], "u32"),
        (&["uint", "uint64"], "u64"),
        (&["boolean"], "bool"),
    ] {
        for name in names {
            let source = |ty: &str| format!("fnc f({ty} x): {ty} {{ return x; }}");
            assert_eq!(tokens(&source(name)), tokens(&source(canonical)), "{name}");
        }
    }
}

#[test]
fn members_strings_and_longer_words_keep_their_text() {
    assert_ne!(tokens("x.int64"), tokens("x.int"));
    // The dot of `end.` does not make the next word a member.
    assert_eq!(tokens("end. int64"), tokens("end. int"));
    assert_ne!(tokens("\"int64\""), tokens("\"int\""));
    assert_ne!(tokens("int64x"), tokens("int"));
    assert_eq!(tokens("int /* int64 */"), tokens("int"));
}

#[test]
fn aliases_compile_and_never_change_the_width() {
    compile("fnc f(x: int64, boolean b): i64 { return b ? x : 0; } pub fnc main(): int64 { return f(42, true); }").unwrap();
    for source in [
        "fnc f(int32 x): int { return 42; } pub fnc main(): int { return f(42); }",
        "fnc f(uint x): int { return 42; } pub fnc main(): int { return f(42); }",
        "fnc f(boolean x): int { return 42; } pub fnc main(): int { return f(1); }",
    ] {
        assert!(compile(source).is_err(), "{source}");
    }
}
