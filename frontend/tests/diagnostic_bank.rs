use atto_compiler::{compile, compile_isolated_core};

#[test]
fn keyword_diagnostics_precede_lowering() {
    for compile_profile in [compile, compile_isolated_core] {
        for token in ["throw!", "raise!", "panic!", "copy!!", "trap!?"] {
            let src = format!("fnc main() : int {{ {token}x; return 1; }}");
            let err = compile_profile(&src).unwrap_err();
            assert_eq!(err.code, "E_BANG_KEYWORD_WHITESPACE", "{src}");
            assert_eq!((err.pos.line, err.pos.col), (1, 20));
        }
        for gap in [" ", " /* gap */ ", "\n"] {
            let src = format!("fnc main() : int {{ rt{gap}fail; return 1; }}");
            assert_eq!(compile_profile(&src).unwrap_err().code, "E_REMOVED_RT_FAIL");
        }
        for trivia in ["", "/* rt fail; throw!x; */", "// rt fail;\n"] {
            let src = format!("fnc main() : int {{ {trivia} return 1; }}");
            assert!(compile_profile(&src).unwrap().starts_with(b"\0asm"));
        }
    }
}

#[test]
fn separators_and_comparisons() {
    for text in [
        "trap!? x",
        "copy!! x",
        "throw! x",
        "trap!=x",
        "trap!eq x",
        "thrower!x",
    ] {
        if let Err(d) = atto_compiler::lexer::lex(text) {
            assert_ne!(d.code, "E_BANG_KEYWORD_WHITESPACE", "{text}");
        }
    }
}
