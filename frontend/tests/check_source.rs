//! `check_source` gives other backends the program that `compile` lowers.
use atto_compiler::{check_source, compile, wasm};

#[test]
fn check_source_is_the_program_compile_lowers() {
    let sources = [
        // ordinary, attached struct, fixed array, dotted module
        "pub fnc main(): int { stdio.println(1); return 0; }",
        "type Point = struct { int x; int y; } with {
            constructor(int x, int y) { self.x = x; self.y = y; }
            mtd int • sum() { return self.x + self.y; }
         }
         pub fnc main(): int { let p = Point(1, 2); return p.sum(); }",
        "define class Row as pub let mut Array<int> cells = Array.of(20, 3, 4); end
         pub fnc main(): int { let mut Row r = new Row(); r.cells[0] = 2; return r.cells[0]; }",
        "define module A.b as pub fnc f(): int { return 42; } end pub fnc main(): int { return A.b.f(); }",
    ];
    for source in sources {
        assert_eq!(wasm::emit(&check_source(source).unwrap()), compile(source).unwrap(), "{source}");
    }
}

#[test]
fn check_source_gives_the_same_errors_as_compile() {
    for source in [
        "pub fnc main(): int { return true; }",
        "define actor A receives int as receive(ActorMail<int> mail): void { return; } end define state on actor A { int n; } pub fnc main(): int { return 0; }",
        "pub fnc main(): int { return",
    ] {
        let (a, b) = (check_source(source).unwrap_err(), compile(source).unwrap_err());
        assert_eq!((a.code, a.pos.line, a.pos.col, a.message), (b.code, b.pos.line, b.pos.col, b.message));
    }
}
