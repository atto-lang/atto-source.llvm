use atto_compiler::compile;

const CLASS: &str = "pub define class Box as
  let int x = 0;
  pub constructor(int n) { self.x = n; }
  pub answer():int { return self.x; }
end
pub fnc main():int { return Box::new(42).answer(); }";

const STRUCT: &str = "define struct Point { int x; int y; } with {
  constructor() { self.x=40; self.y=2; }
  mtd int • sum() { return self.x+self.y; }
}
pub fnc main():int { let p=Point::make(); return p.sum(); }";

#[test]
fn qualified_forms_emit_the_same_guest() {
    for (source, entry, prefix) in [
        (CLASS, "Box::new", "new Box"),
        (STRUCT, "Point::make", "make Point"),
    ] {
        let bytes = compile(source).unwrap();
        assert!(bytes.starts_with(b"\0asm"));
        assert_eq!(bytes, compile(&source.replace(entry, prefix)).unwrap());
    }
}

#[test]
fn nominal_resolution_and_initialization_are_mandatory() {
    for (expr, code) in [
        ("Box::new()", "E_ARITY"),
        ("Box::make(42)", "E_TYPE"),
        ("Missing::new(42)", "E_UNBOUND"),
        ("Box::new(true)", "E_TYPE"),
    ] {
        assert_eq!(
            compile(&CLASS.replace("Box::new(42)", expr))
                .unwrap_err()
                .code,
            code
        );
    }
    assert_eq!(
        compile(&STRUCT.replace("self.y=2;", "")).unwrap_err().code,
        "E_STRUCT_INIT"
    );
    assert_eq!(
        compile(&STRUCT.replace("Point::make", "Point::new"))
            .unwrap_err()
            .code,
        "E_TYPE"
    );
}
