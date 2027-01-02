//! `set place <- value` is the only simple reassignment in atto-spec
//! (spec/27-optional-and-named-arguments.md). It must behave exactly like the
//! older bare assignment, including every ownership check.
use atto_compiler::compile;

fn program(body: &str) -> String {
    format!(
        "define class Cell as pub let int value = 1; end
         fnc twice(int n): int {{ return n * 2; }}
         pub fnc main(): int {{ {body} }}"
    )
}

#[test]
fn arrow_and_bare_assignment_emit_identical_wasm() {
    for (arrow, bare) in [
        ("let a = 1; set a <- a + 1; return a;", "let a = 1; a = a + 1; return a;"),
        ("let a = 1; val b = 2; set a <- b; return a + b;", "let a = 1; val b = 2; a = b; return a + b;"),
        ("let a = 1; set a <- -a; return a;", "let a = 1; a = -a; return a;"),
        ("let a = 1; set a <- twice(a); return a;", "let a = 1; a = twice(a); return a;"),
        ("let a = true; val n = 3; set a <- n > 4; return a ? 1 : 2;", "let a = true; val n = 3; a = n > 4; return a ? 1 : 2;"),
        (
            "let s = 0; for (let i = 0; i < 4; set i <- i + 1) { set s <- s + i; } return s;",
            "let s = 0; for (let i = 0; i < 4; set i <- i + 1) { set s <- s + i; } return s;",
        ),
        ("let s = \"a\"; set s <- \"b\"; return s eq \"b\" ? 42 : 1;", "let s = \"a\"; s = \"b\"; return s eq \"b\" ? 42 : 1;"),
        ("let x = new Cell(); set x <- new Cell(); return x.value;", "let x = new Cell(); x = new Cell(); return x.value;"),
    ] {
        let left = compile(&program(arrow)).unwrap_or_else(|e| panic!("{arrow}: {e}"));
        assert_eq!(left, compile(&program(bare)).unwrap(), "{arrow}");
    }
}

#[test]
fn arrow_keeps_every_assignment_check() {
    for (body, code) in [
        ("val a = 1; set a <- a + 1; return a;", "E_IMMUTABLE"),
        ("let a = 1; set a <- a > 0; return a;", "E_TYPE"),
        ("set a <- 1; return 0;", "E_UNBOUND"),
        ("let x = new Cell(); val y = new Cell(); set x <- y; return y.value;", "E_MOVED"),
        // The arrow retires a named source; strings have no move tracking here.
        ("let s = \"a\"; val t = \"b\"; set s <- t; return 0;", "E_OWNERSHIP"),
        ("let s = \"a\"; val t = \"b\"; set s <- true ? t : \"c\"; return 0;", "E_OWNERSHIP"),
    ] {
        assert_eq!(compile(&program(body)).unwrap_err().code, code, "{body}");
    }
    assert!(compile(&program("let a = 1; set a < - 2; return a;")).is_err());
}
