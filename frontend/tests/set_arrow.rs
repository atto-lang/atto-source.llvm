//! `set place <- value` is the only simple reassignment in atto-spec
//! (spec/27-optional-and-named-arguments.md). It must behave exactly like the
//! older bare assignment, including every ownership check.
use atto_compiler::compile;

fn program(body: &str) -> String {
    format!(
        "define class Cell as pub let int value = 1; end
         define actor Worker as receive(ActorMail<int> mail): void {{ return; }} end
         fnc twice(int n): int {{ return n * 2; }}
         fnc half(int n): Result<int,string> {{ if n < 8 then return Err(\"small\"); fi return Ok(4); }}
         pub fnc main(): int {{ val w = spawn Worker(); {body} }}"
    )
}

#[test]
fn the_arrow_writes_and_the_old_forms_are_refused() {
    for body in [
        "let a = 1; set a <- a + 1; return a;",
        "let a = 1; val b = 2; set a <- b; return a + b;",
        "let a = 1; set a <- -a; return a;",
        "let a = 1; set a <- twice(a); return a;",
        "let a = true; val n = 3; set a <- n > 4; return a ? 1 : 2;",
        "let s = 0; for (let i = 0; i < 4; set i <- i + 1) { set s <- s + i; } return s;",
        "let s = \"a\"; set s <- \"b\"; return s eq \"b\" ? 42 : 1;",
        "let s = \"a\"; val t = \"b\"; set s <- t; return s eq t ? 42 : 1;",
        "let s = \"a\"; val t = \"b\"; set s <- true ? t : \"c\"; return s eq t ? 42 : 1;",
        "let x = new Cell(); set x <- new Cell(); return x.value;",
        "let mut Option<int> a = None; val Option<int> b = Some(5); set a <- b; set a <- true ? b : a; return 0;",
        "let mut Option<Result<int,string>> a = None; val Option<Result<int,string>> b = Some(Ok(5)); set a <- b; return 0;",
        "let mut a = half(8); val b = half(7); set a <- b; match b over on Ok(n) -> { return n; } on Err(_) -> { return 0; } end",
        "let mut a = w.send(1); val b = w.send(2); set a <- b; return b.is_ok() ? 1 : 2;",
    ] {
        compile(&program(body)).unwrap_or_else(|e| panic!("{body}: {e}"));
    }
    for body in [
        "let a = 1; a = 2; return a;",
        "let a = 1; set a = 2; return a;",
        "let a = 1; if a eq 1 then a = 2; fi return a;",
        "let s = 0; for (let i = 0; i < 4; i = i + 1) { s += i; } return s;",
        "let s = 0; for (let i = 0; i < 4; set i = i + 1) { s += i; } return s;",
        "let x = new Cell(); x = new Cell(); return x.value;",
    ] {
        assert_eq!(compile(&program(body)).unwrap_err().code, "E_ASSIGN_NEEDS_ARROW", "{body}");
    }
}

#[test]
fn arrow_keeps_every_assignment_check() {
    for (body, code) in [
        ("val a = 1; set a <- a + 1; return a;", "E_IMMUTABLE"),
        ("let a = 1; set a <- a > 0; return a;", "E_TYPE"),
        ("set a <- 1; return 0;", "E_UNBOUND"),
        ("let x = new Cell(); val y = new Cell(); set x <- y; return y.value;", "E_MOVED"),
        // The arrow takes the whole value; it never unwraps one.
        ("let n = 0; val Option<int> b = Some(5); set n <- b; return n;", "E_TYPE"),
        ("let n = 0; val b = half(8); set n <- b; return n;", "E_TYPE"),
        ("let n = 0; val b = w.send(1); set n <- b; return n;", "E_TYPE"),
    ] {
        assert_eq!(compile(&program(body)).unwrap_err().code, code, "{body}");
    }
    assert!(compile(&program("let a = 1; set a < - 2; return a;")).is_err());
}
