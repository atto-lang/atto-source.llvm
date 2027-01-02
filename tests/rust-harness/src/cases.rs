//! The programs of the larger test tables: a name, the source, and for a program
//! the compiler must refuse, a part of the message it must print.

/// A name and a program.
pub type Program = (&'static str, &'static str);
/// A program that must be refused, and why.
pub type Refused = (&'static str, &'static str, &'static str);

/// The main function of a program that does not write its own.
pub const RETURNS_0: &str = "pub fnc main(): int { return 0; }\n";

const ASYNC: &str = "native async/channel/select boundary unsupported";
const CONFLICT: &str = "conflicting active native borrow";
const BORROWED: &str = "borrowed reference may only be passed";
const POINTER: &str = "pointer-style rt operation is not valid Oreslang source";

/// Ownership, async, channel and pointer forms that are not lowered.
pub const OWNERSHIP: &[Refused] = &[
    (
        "suspends borrowed callable",
        "suspends fnc read(borrow int x): int { return x; }",
        "native suspends declaration requires suspension-aware borrow checking",
    ),
    (
        "critical callable",
        "critical fnc read(borrow int x): int { return x; }",
        "native critical declaration requires compiler lowering",
    ),
    ("copy cannot box borrowed reference", "fnc read(int x): int { return rt copy (rt borrow x); }", BORROWED),
    ("share cannot box borrowed reference", "fnc read(int x): int { return share! (rt borrow x); }", BORROWED),
    (
        "public owned qualifier",
        "pub fnc main(): int { const value: owned int = 42; return 0; }",
        "experimental owned int requires",
    ),
    (
        "requires no alloc cannot be an unchecked promise",
        "fnc read(int x): int requires no_alloc { return x; }",
        "native requires clause awaits verified",
    ),
    ("await", "pub fnc main(): int { return await next; }", ASYNC),
    ("async fnc", "pub async fnc main(): int { return 42; }", "E_UNSUPPORTED: closed root requires a typed TaskFuture or Future binding"),
    ("actor fnc", "actor fnc main(): int { return 42; }", "native actor/async declaration"),
    ("select", "pub fnc main(): int { select { default: { return 1; } } return 42; }", ASYNC),
    ("nb select", "pub fnc main(): int { nb select { default: { return 1; } } return 42; }", ASYNC),
    ("do select", "pub fnc main(): int { do select { default: { return 1; } } return 42; }", ASYNC),
    ("do nb select", "pub fnc main(): int { do nb select { default: { return 1; } } return 42; }", ASYNC),
    ("dynamic select", "pub fnc main(): int { return select from cases; }", ASYNC),
    ("nb dynamic select", "pub fnc main(): int { return nb select from cases; }", ASYNC),
    ("readch", "pub fnc main(): int { return readch messages; }", ASYNC),
    ("nb readch", "pub fnc main(): int { return nb readch messages; }", ASYNC),
    ("do readch", "pub fnc main(): int { do readch messages; return 42; }", ASYNC),
    ("do nb readch", "pub fnc main(): int { do nb readch messages; return 42; }", ASYNC),
    ("writech", "pub fnc main(): int { writech messages, 1; return 42; }", ASYNC),
    ("nb writech", "pub fnc main(): int { nb writech messages, 1; return 42; }", ASYNC),
    ("do writech", "pub fnc main(): int { do writech messages, 1; return 42; }", ASYNC),
    ("do nb writech", "pub fnc main(): int { do nb writech messages, 1; return 42; }", ASYNC),
    (
        "generator yield",
        "generator fnc main(): int { yield 42; return 0; }",
        "bare native generator declaration requires",
    ),
    (
        "cooperate",
        "pub fnc main(): int { return rt cooperate; }",
        "native rt cooperate requires verified heap-owned continuation lowering",
    ),
    ("pointer ref is gated", "pub fnc main(int x): int { return rt ref x; }", POINTER),
    ("pointer unref is gated", "pub fnc main(int x): int { return rt unref x; }", POINTER),
    ("pointer deref is gated", "pub fnc main(int x): int { return rt deref x; }", POINTER),
    ("borrow", "pub fnc main(int x): int { return rt borrow x; }", BORROWED),
    ("borrow mut", "pub fnc main(int x): int { return rt mut borrow x; }", BORROWED),
    (
        "take from borrowed parameter",
        "fnc view(borrow int x): int { return rt take x; }",
        "cannot rt take through a borrowed parameter",
    ),
    (
        "borrow of temporary",
        "fnc view(borrow int x): int { return x; } pub fnc main(): int { return view(rt borrow (40 + 2)); }",
        "native borrow requires an addressable named int parameter",
    ),
    (
        "const local cannot gain exclusive loan",
        "fnc mutate(borrow mut int x): int { return x; } pub fnc main(): int { const fixed: int = 42; return mutate(rt mut borrow fixed); }",
        "cannot mutably borrow immutable owner",
    ),
    (
        "immutable/exclusive conflict",
        "fnc join(borrow int a, borrow mut int b): int { return a + b; } fnc invoke(int x): int { return join(rt borrow x, rt mut borrow x); }",
        CONFLICT,
    ),
    (
        "exclusive/exclusive conflict",
        "fnc join(borrow mut int a, borrow mut int b): int { return a + b; } fnc invoke(int x): int { return join(rt mut borrow x, rt mut borrow x); }",
        CONFLICT,
    ),
    (
        "move during shared loan",
        "fnc use(borrow int a, int b): int { return a + b; } fnc invoke(int x): int { return use(rt borrow x, rt take x); }",
        "cannot move int while borrow is active",
    ),
    (
        "read during exclusive loan",
        "fnc use(borrow mut int a, int b): int { return a + b; } fnc invoke(int x): int { return use(rt mut borrow x, x); }",
        "read conflicts with active mutable borrow",
    ),
    (
        "nested call loan conflict",
        "fnc inner(borrow mut int b): int { return b; } fnc outer(borrow int a, int b): int { return a + b; } fnc invoke(int x): int { return outer(rt borrow x, inner(rt mut borrow x)); }",
        CONFLICT,
    ),
    (
        "borrow mode mismatch",
        "fnc use(borrow mut int a): int { return a; } fnc invoke(int x): int { return use(rt borrow x); }",
        "borrow mode does not match borrowed parameter",
    ),
    (
        "exclusive borrow instead of value",
        "fnc use(int a): int { return a; } fnc invoke(): int { let int x = 1; return use(rt mut borrow x); }",
        BORROWED,
    ),
    (
        "value instead of borrowed",
        "fnc use(borrow int a): int { return a; } fnc invoke(int x): int { return use(x); }",
        "borrowed argument requires explicit rt borrow",
    ),
    (
        "shared cannot strengthen to mutable",
        "fnc inner(borrow mut int a): int { return a; } fnc outer(borrow int x): int { return inner(rt mut borrow x); }",
        "cannot mutably reborrow shared parameter",
    ),
    (
        "mutable reborrow double exclusive",
        "fnc inner(borrow mut int a, borrow mut int b): int { return a + b; } fnc outer(borrow mut int x): int { return inner(rt mut borrow x, rt mut borrow x); }",
        CONFLICT,
    ),
    (
        "mutable reborrow then shared",
        "fnc inner(borrow mut int a, borrow int b): int { return a + b; } fnc outer(borrow mut int x): int { return inner(rt mut borrow x, rt borrow x); }",
        CONFLICT,
    ),
    (
        "shared reborrow then mutable",
        "fnc inner(borrow int a, borrow mut int b): int { return a + b; } fnc outer(borrow mut int x): int { return inner(rt borrow x, rt mut borrow x); }",
        CONFLICT,
    ),
    (
        "read during exclusive reborrow",
        "fnc inner(borrow mut int a, int b): int { return a + b; } fnc outer(borrow mut int x): int { return inner(rt mut borrow x, x); }",
        "read conflicts with active mutable borrow",
    ),
    (
        "reborrow then await",
        "fnc inner(borrow int a, int b): int { return a + b; } fnc outer(borrow int x): int { return inner(rt borrow x, await next); }",
        ASYNC,
    ),
    (
        "reborrow then select",
        "fnc inner(borrow int a, int b): int { return a + b; } fnc outer(borrow mut int x): int { return inner(rt borrow x, select {}); }",
        ASYNC,
    ),
    (
        "borrow then await",
        "fnc use(borrow int a, int b): int { return a + b; } fnc invoke(int x): int { return use(rt borrow x, await next); }",
        ASYNC,
    ),
    (
        "borrow then select",
        "fnc use(borrow int a, int b): int { return a + b; } fnc invoke(int x): int { return use(rt borrow x, select {}); }",
        ASYNC,
    ),
    (
        "borrow then nb select",
        "fnc use(borrow int a, int b): int { return a + b; } fnc invoke(int x): int { return use(rt borrow x, nb select {}); }",
        ASYNC,
    ),
    (
        "borrow then do nb select",
        "fnc use(borrow int a, int b): int { return a + b; } fnc invoke(int x): int { return use(rt borrow x, do nb select {}); }",
        ASYNC,
    ),
    (
        "borrow then readch",
        "fnc use(borrow int a, int b): int { return a + b; } fnc invoke(int x): int { return use(rt borrow x, readch channel); }",
        ASYNC,
    ),
    (
        "borrow then do readch",
        "fnc use(borrow int a, int b): int { return a + b; } fnc invoke(int x): int { return use(rt borrow x, do readch channel); }",
        ASYNC,
    ),
    (
        "borrow then do nb readch",
        "fnc use(borrow int a, int b): int { return a + b; } fnc invoke(int x): int { return use(rt borrow x, do nb readch channel); }",
        ASYNC,
    ),
    (
        "borrow then writech",
        "fnc use(borrow int a, int b): int { return a + b; } fnc invoke(int x): int { return use(rt borrow x, writech channel); }",
        ASYNC,
    ),
    (
        "borrow then do nb writech",
        "fnc use(borrow int a, int b): int { return a + b; } fnc invoke(int x): int { return use(rt borrow x, do nb writech channel); }",
        ASYNC,
    ),
    (
        "borrow then rt cooperate",
        "fnc use(borrow int a, int b): int { return a + b; } fnc invoke(int x): int { return use(rt borrow x, rt cooperate); }",
        "native rt cooperate requires verified heap-owned continuation lowering",
    ),
    (
        "borrow moved parameter",
        "fnc use(borrow int a): int { return a; } fnc invoke(int x): int { return rt take x + use(rt borrow x); }",
        "borrow of explicitly moved int",
    ),
];

/// Option, Result, Future and Observable composition.
pub const COMPOSITION: &[Program] = &[
    (
        "option flat map",
        r"pub fnc main(): int {
  val Option<int> value = Some(3);
  return value.flat_map(|int n| -> { return Some(n + 1); }).unwrap();
}
",
    ),
    (
        "result map err",
        r#"pub fnc main(): int {
  val Result<int, string> value = Err("bad");
  return value.map_err(|string e| -> { return e; }).unwrap();
}
"#,
    ),
    (
        "future flat map",
        r"async fnc seed(): int { return 4; }
pub fnc main(): int {
  val Future<int> done = seed().flat_map(|int x| -> { return seed(); });
  return await done;
}
",
    ),
    (
        "observable filter map",
        r"pub fnc main(): int {
  val Observable<int> s = from_values([1,2,3]);
  val Observable<int> filtered = filter_map(s, |int n| -> { return Some(n); });
  return 0;
}
",
    ),
    (
        "stream filter map",
        r"pub fnc main(): int {
  val Stream<int> s = make_stream();
  val Stream<int> selected = s.filter_map(|int n| -> { return Some(n); });
  return 0;
}
",
    ),
    (
        "channel not observable",
        r"pub fnc main(): int {
  val Channel<int> c = Channel.new<int>(0);
  val Observable<int> o = c;
  return 0;
}
",
    ),
    (
        "postfix result return",
        r#"fnc read_value(): Result<int, string> {
  val Result<int, string> x = Err("bad");
  val int n = x?;
  return Ok(n);
}
pub fnc main(): int { return 42; }
"#,
    ),
    (
        "postfix option return",
        r"fnc read_value(): Option<int> {
  val Option<int> x = None;
  val int n = x?;
  return Some(n);
}
pub fnc main(): int { return 42; }
",
    ),
    (
        "postfix try catch throw",
        r#"fnc read_value(): int throws Error {
  try {
    val Result<int, Error> x = Err(Error("bad"));
    return x?;
  } catch (err) { return 42; }
}
pub fnc main(): int { return read_value(); }
"#,
    ),
    (
        "raise bypasses catch",
        r#"pub fnc main(): int {
  try { raise Error("raised"); } catch (err) { return 42; }
  return 0;
}
"#,
    ),
    ("panic supervisor", r#"pub fnc main(): int { panic Error("fatal"); return 42; }"#),
    (
        "postfix result to option",
        r#"fnc bad():Option<int>{val Result<int,string> x=Err("bad");val int n=x?;return Some(n);} pub fnc main():int{return 42;}"#,
    ),
    (
        "postfix option to result",
        "fnc bad():Result<int,string>{val Option<int> x=None;val int n=x?;return Ok(n);} pub fnc main():int{return 42;}",
    ),
    (
        "postfix result error mismatch",
        r#"fnc bad():Result<int,bool>{val Result<int,string> x=Err("bad");val int n=x?;return Ok(n);} pub fnc main():int{return 42;}"#,
    ),
    (
        "postfix future without await",
        "fnc bad(Future<Result<int,string>> f):Result<int,string>{val int n=f?;return Ok(n);} pub fnc main():int{return 42;}",
    ),
    (
        "postfix result scalar throws",
        r#"fnc bad():int throws Error{val Result<int,Error> x=Err(Error("bad"));return x?;} pub fnc main():int{return 42;}"#,
    ),
];

const CLASS_SLOT: &str = "NATIVE_PRIVATE_ABSTRACT_UNSUPPORTED";
const PRIVATE_SLOT: &str = "native private abstract method slots unsupported";
const INGRESS: &str = "NATIVE_ACTOR_INGRESS_UNSUPPORTED";

/// Abstract methods, and actors with an unsupported receive.
pub const ABSTRACT: &[Refused] = &[
    (
        "abstract class explicit fnc",
        r"define abstract class Framework as
  private abstract fnc receive(int value): int;
end
",
        PRIVATE_SLOT,
    ),
    (
        "class private abstract fnc",
        r"define class Framework as
  private abstract fnc receive(int value): int;
end
",
        CLASS_SLOT,
    ),
    (
        "class private abstract shorthand",
        r"define class Framework as
  private abstract receive(int value): int;
end
",
        CLASS_SLOT,
    ),
    (
        "class inheritance slot substrate",
        r"define class Worker extends Framework as
end
",
        CLASS_SLOT,
    ),
    (
        "generic abstract class",
        r"define abstract class Framework<T> as
  private abstract fnc receive(T value): T;
end
",
        PRIVATE_SLOT,
    ),
    (
        "actor explicit self receive",
        r"define actor Worker as
  receive(self, ActorMail<int> mail): void { return; }
end
",
        INGRESS,
    ),
    (
        "actor unsupported mail payload",
        r"define actor Worker as
  state { let state: int = 0; }
  receive(ActorMail<bool> mail): void { return; }
end
",
        "NATIVE_ACTOR_RECEIVES_TYPE_UNSUPPORTED",
    ),
    (
        "actor private abstract receive",
        r"define actor Worker as
  state { let state: int = 0; }
  private abstract receive(ActorMail<int> mail): void;
end
",
        INGRESS,
    ),
];

/// Class fields with an initial value; each program returns 42.
pub const FIELDS: &[Program] = &[
    (
        "canonical",
        r"define class Foo as
  pub int a: 13
  pub final int b: 29
end
pub fnc main(): int {
  let mut Foo f = new Foo();
  return f.a + f.b;
}
",
    ),
    (
        "final const literal",
        r"define class Foo as
  pub int a: 13
  pub final const int b: 29
end
pub fnc main(): int {
  let mut Foo f = new Foo();
  return f.a + f.b;
}
",
    ),
    (
        "compatibility",
        r"define class Foo as
  pub int a = 13
  pub final int b = 29
end
pub fnc main(): int {
  let mut Foo f = new Foo();
  return f.a + f.b;
}
",
    ),
    (
        "legacy let",
        r"define class Foo as
  pub let int a: 13;
  pub let int b = 29;
end
pub fnc main(): int {
  let mut Foo f = new Foo();
  f.a = 13;
  return f.a + f.b;
}
",
    ),
];

const LITERAL: &str = "class field requires i64 literal initializer";
const REASSIGN: &str = "cannot reassign final class field";

/// Class fields that must be refused.
pub const BAD_FIELDS: &[Refused] = &[
    (
        "final const constructor param reject",
        r"define class Foo as
  pub final const int a: input;
  constructor(int input) { return; }
end
pub fnc main(): int { let Foo f = new Foo(42); return f.a; }
",
        LITERAL,
    ),
    (
        "private default field",
        r"define class Foo as
  int a: 5
end
pub fnc main(): int {
  let Foo f = new Foo();
  return f.a;
}
",
        "private class field",
    ),
    (
        "same line field without semicolon",
        r"define class Foo as
  pub int a: 5 int b: 9
end
",
        "class field requires ';' or a line break",
    ),
    (
        "final const runtime reject",
        r"define class Foo as
  pub final const int a: calculate();
end
",
        LITERAL,
    ),
    (
        "final const expression native reject",
        r"define class Foo as
  pub final const int a: (2 + 3);
end
",
        LITERAL,
    ),
    (
        "final const overflow reject",
        r"define class Foo as
  pub final const int a: 9223372036854775808;
end
",
        "integer literal overflows signed 64-bit result",
    ),
    (
        "final const reassign",
        r"define class Foo as
  pub final const int a: 5;
end
pub fnc main(): int {
  let mut Foo f = new Foo();
  f.a = 6;
  return f.a;
}
",
        REASSIGN,
    ),
    (
        "final const take",
        r"define class Foo as
  pub final const int a: 5;
end
pub fnc main(): int {
  let mut Foo f = new Foo();
  return rt take f.a;
}
",
        "cannot take final class field",
    ),
    (
        "final reassign",
        r"define class Foo as
  pub final int a: 5;
end
pub fnc main(): int {
  let mut Foo f = new Foo();
  f.a = 9;
  return f.a;
}
",
        REASSIGN,
    ),
    (
        "final take",
        r"define class Foo as
  pub final int a: 42;
end
pub fnc main(): int {
  let mut Foo f = new Foo();
  return rt take f.a;
}
",
        "cannot take final class field",
    ),
    (
        "final after owner move",
        r"define class Foo as
  pub final int a: 5;
end
pub fnc main(): int {
  let mut Foo f = new Foo();
  let mut Foo moved = rt take(f);
  moved.a = 9;
  return moved.a;
}
",
        REASSIGN,
    ),
    (
        "final conditional write",
        r"define class Foo as
  pub final int a: 5;
end
pub fnc main(): int {
  let mut Foo f = new Foo();
  if (f.a == 5) {
    f.a = 6;
  } else {
    f.a = 7;
  } fi
  return f.a;
}
",
        REASSIGN,
    ),
    (
        "bad native field type",
        r"define class Foo as
  string a: 100;
end
",
        "class field initializer type",
    ),
];

/// Complete type declarations; each program returns 7.
pub const TYPES: &[Program] = &[
    ("declared int", "declare type Code = int; fnc id(Code n):Code{return n;} pub fnc main():int{return id(7);}"),
    ("defined int", "define type Code = int; fnc id(Code n):Code{return n;} pub fnc main():int{return id(7);}"),
    ("public int", "declare pub type Code = int; fnc id(Code n):Code{return n;} pub fnc main():int{return id(7);}"),
    ("prefix public int", "pub declare type Code = int;"),
    ("legacy public define", "pub define type Code = int;"),
    (
        "module scope alias",
        "define module foo as declare type Code = int; fnc id(Code n):Code{return n;} pub fnc main():int{return id(7);} end",
    ),
    (
        "bool alias",
        "declare type Flag = bool; fnc ready(Flag n):Flag{return n;} pub fnc main():int{return ready(true)?7:0;}",
    ),
    (
        "forward target chain",
        "declare type Code = Raw; declare type Raw = int; fnc id(Code n):Code{return n;} pub fnc main():int{return id(7);}",
    ),
    (
        "defined chain",
        "define type Raw = int; define type Code = Raw; fnc id(Code n):Code{return n;} pub fnc main():int{return id(7);}",
    ),
    ("descriptor only trait", "define trait Printable as end"),
    ("descriptor only interface", "define interface Named as end"),
];

const COLLISION: &str = "TYPE_DECL_NAME_COLLISION";
const BRIDGE: &str = "CONSTRAINT_VALIDATION_BRIDGE_REQUIRED";

/// Type declarations that must be refused.
pub const BAD_TYPES: &[Refused] = &[
    ("missing definition", "declare type Missing;", "TYPE_ONLY_INCOMPLETE_DEFINITION"),
    ("incomplete before definition", "declare type Code; define type Code = int;", "TYPE_ONLY_INCOMPLETE_DEFINITION"),
    ("duplicate declaration", "declare type Code = int; declare type Code = int;", COLLISION),
    ("duplicate definition", "define type Code = int; define type Code = bool;", COLLISION),
    ("visibility widen", "declare type Code = int; define pub type Code = int;", COLLISION),
    ("visibility narrow", "declare pub type Code = int; define type Code = int;", COLLISION),
    ("refined runtime value", "define type Code = int with min 0 and max 5; fnc id(Code n):Code{return n;}", BRIDGE),
    (
        "refined chain runtime value",
        "define type Code = int with min 0 and max 5; declare type Raw = Code; fnc id(Raw n):Raw{return n;}",
        BRIDGE,
    ),
    ("unsupported refinement expression", "define type Code = int with value gte 0 and value lte 5;", "CONSTRAINT"),
    ("unsupported refinement language", "define type Code = int as positive integer;", "expected ';'"),
    (
        "string length refinement",
        "define type Code = string with min_length 2 and max_length 4 and chars ascii_letters;",
        "CONSTRAINT",
    ),
    ("string ascii refinement", "define type Code = string with chars ascii_uppercase;", "CONSTRAINT"),
    ("string unicode refinement", "define type Code = string with chars uppercase;", "CONSTRAINT"),
    ("string han refinement", "define type Code = string with chars han;", "CONSTRAINT"),
    ("generic declare", "declare type Code<T> = int;", "TYPE_ONLY_GENERIC_UNSUPPORTED"),
    ("generic define", "define type Code<T> = int;", "TYPE_ONLY_GENERIC_UNSUPPORTED"),
    ("incomplete trait", "declare trait Printable;", "expected 'as'"),
    ("incomplete interface", "declare interface Named;", "expected 'as'"),
    ("enum runtime layout", "define enum Status as Success = 1; end", "native user-defined tagged enum"),
    ("actor not type only", "declare actor Worker;", "NATIVE_ACTOR_FORWARD_UNRESOLVED"),
    ("enum not type only", "declare enum Status;", "TYPE_ONLY_INVALID_KIND"),
    ("non scalar generic alias", "define type Code = Option<int>;", "expected ';'"),
    ("self alias", "define type Code = Code;", "TYPE_ALIAS_CYCLE"),
    ("mutual alias cycle", "define type One = Two; define type Two = One;", "TYPE_ALIAS_CYCLE"),
    ("unknown alias target", "define type Raw = Missing;", "TYPE_ALIAS_UNKNOWN_TARGET"),
    ("builtin shadowing", "define type int = bool;", "identifier"),
    ("string builtin shadowing", "define type String = int;", "TYPE_DECL_RESERVED_BUILTIN"),
    ("class collision", "define type Crate = int; define class Crate as pub let int count = 1; end", COLLISION),
    (
        "actor collision",
        "define type Worker = int; define actor Worker as state { let count:int=0; } pub fnc on_message(int n):int{return n;} end",
        COLLISION,
    ),
    (
        "borrow bool alias",
        "declare type Flag = bool; fnc invalid(borrow Flag n):bool{return n;}",
        "native bool borrow ABI is not yet admitted",
    ),
    (
        "bool as int return",
        "declare type Flag = bool; fnc bad(Flag n):int{return n;}",
        "native function return requires int, got bool",
    ),
    (
        "int as bool argument",
        "declare type Code = int; fnc id(Code n):Code{return n;} pub fnc main():int{return id(true);}",
        "requires int, got bool",
    ),
    ("trait as value", "define trait Crate as end fnc invalid(Crate n):int{return 7;}", "TYPE_ALIAS_KIND_MISMATCH"),
    ("use before declaration", "fnc id(Code n):Code{return n;} define type Code = int;", "unknown native class type"),
];

/// Calls with positional and named arguments; each program returns 42.
pub const PARAMETERS: &[Program] = &[
    (
        "positional call",
        "fnc sum(int first,int second):int{return first+second;}pub fnc main():int{return sum(40,2);}",
    ),
    (
        "named scalar call",
        "fnc sum(int first,int second):int{return first+second;}pub fnc main():int{return sum(second:2,first:40);}",
    ),
    (
        "namefirst positional",
        "fnc sum(first:int,second:int):int{return first+second;}pub fnc main():int{return sum(40,2);}",
    ),
    (
        "namefirst named reordered",
        "fnc sum(first:int,second:int):int{return first+second;}pub fnc main():int{return sum(second:2,first:40);}",
    ),
    (
        "mixed declaration styles",
        "fnc sum(int first,second:int):int{return first+second;}pub fnc main():int{return sum(first:40,second:2);}",
    ),
];

const OPTIONAL: &str = "E_OPTIONAL_FORMAL_ABI_UNSUPPORTED";

/// Parameters that may be left out, and defaults.
pub const BAD_PARAMETERS: &[Refused] = &[
    ("name omission", "fnc f(int value?):int{return 42;}", OPTIONAL),
    ("nontrailing omission", "fnc f(int first?,int second):int{return second;}", OPTIONAL),
    ("default omission", "fnc f(int value?=42):int{return value;}", OPTIONAL),
    ("double question", "fnc f(int? value?):int{return 42;}", OPTIONAL),
    (
        "default without marker",
        "fnc f(int value=42):int{return value;}",
        "E_PARAMETER_DEFAULT_REQUIRES_NAME_QUESTION",
    ),
    ("optional void return", "fnc f():void?{return;}", "E_OPTION_RETURN_ABI_UNSUPPORTED"),
    ("optional generic", "fnc f<T>(T? value):int{return 42;}", "E_OPTION_TYPE_ABI_UNSUPPORTED"),
    (
        "optional argument omitted",
        "fnc f(int? value):int{return 42;}pub fnc main():int{return f();}",
        "wrong call arity",
    ),
    ("namefirst omittable", "fnc f(value?:int):int{return 42;}", OPTIONAL),
    ("namefirst defaulted omission", "fnc f(value?:int=42):int{return value;}", OPTIONAL),
    ("namefirst omittable option", "fnc f(value?:int?):int{return 42;}", OPTIONAL),
    (
        "namefirst default requires marker",
        "fnc f(value:int=42):int{return value;}",
        "E_PARAMETER_DEFAULT_REQUIRES_NAME_QUESTION",
    ),
];

/// Classes with `initialize`; each program returns 42.
pub const INITIALIZERS: &[Program] = &[
    (
        "typed arrow double colon",
        r"pub define class Connection as
  pub int answer;
  initialize(int id) -> void ::
    self.answer = id;
  end
end
pub fnc main(): int { let Connection c = new Connection(42); return c.answer; }
",
    ),
    (
        "typed arrow newline",
        r"pub define class Connection as
  pub val int answer;
  initialize(int id) -> void
    self.answer = id;
  end
end
pub fnc main(): int { let Connection c = new Connection(42); return c.answer; }
",
    ),
    (
        "typed colon newline",
        r"pub define class Connection as
  pub final int answer;
  initialize(int id): void
    self.answer = id;
  end
end
pub fnc main(): int { let Connection c = new Connection(42); return c.answer; }
",
    ),
    (
        "typed colon braces",
        r"pub define class Connection as
  pub int answer;
  initialize(int id): void {
    self.answer = id;
  }
end
pub fnc main(): int { let Connection c = new Connection(42); return c.answer; }
",
    ),
    (
        "typed with return",
        r"pub define class Connection as
  pub int answer;
  initialize(int id) -> void ::
    self.answer = id;
    return;
  end
end
pub fnc main(): int { let Connection c = new Connection(42); return c.answer; }
",
    ),
    (
        "two fixed fields",
        r"pub define class Connection as
  pub int a;
  pub int b;
  initialize(int left, int right) -> void ::
    self.a = left;
    self.b = right;
  end
end
pub fnc main(): int { let Connection c = new Connection(20,22); return c.a + c.b; }
",
    ),
    (
        "mutable let still reassignable",
        r"pub define class Connection as
  pub let int answer: 40;
end
pub fnc main(): int { let mut Connection c = new Connection(); c.answer = 42; return c.answer; }
",
    ),
    (
        "implicit val has fixed initializer",
        r"pub define class Connection as
  pub int answer: 42;
end
pub fnc main(): int { let Connection c = new Connection(); return c.answer; }
",
    ),
];

/// `initialize` methods that must be refused.
pub const BAD_INITIALIZERS: &[Refused] = &[
    (
        "callable as",
        r"pub define class Connection as
  pub int answer;
  initialize(int id) as
    self.answer = id;
  end
end
pub fnc main(): int { let Connection c = new Connection(42); return c.answer; }
",
        "explicit",
    ),
    (
        "nonvoid",
        r"pub define class Connection as
  pub int answer;
  initialize(int id) -> int ::
    self.answer = id;
  end
end
pub fnc main(): int { let Connection c = new Connection(42); return c.answer; }
",
        "must return void",
    ),
    (
        "missing void",
        r"pub define class Connection as
  pub int answer;
  initialize(int id) {
    self.answer = id;
  }
end
pub fnc main(): int { let Connection c = new Connection(42); return c.answer; }
",
        "requires an explicit",
    ),
    (
        "missing field assignment",
        r"pub define class Connection as
  pub int answer;
  initialize(int id) -> void {}
end
pub fnc main(): int { let Connection c = new Connection(42); return c.answer; }
",
        "must assign every",
    ),
    (
        "duplicate field assignment",
        r"pub define class Connection as
  pub int answer;
  initialize(int id) -> void ::
    self.answer = id;
    self.answer = id;
  end
end
pub fnc main(): int { let Connection c = new Connection(42); return c.answer; }
",
        "more than once",
    ),
    (
        "wrong field",
        r"pub define class Connection as
  pub int answer;
  initialize(int id) -> void ::
    self.unknown = id;
  end
end
pub fnc main(): int { let Connection c = new Connection(42); return c.answer; }
",
        "unknown class field",
    ),
    (
        "call before full initialization",
        r"pub define class Connection as
  pub int answer;
  initialize(int id) -> void ::
    publish(self);
    self.answer = id;
  end
end
pub fnc main(): int { let Connection c = new Connection(42); return c.answer; }
",
        "expected",
    ),
    (
        "early return",
        r"pub define class Connection as
  pub int answer;
  initialize(int id) -> void ::
    return;
    self.answer = id;
  end
end
pub fnc main(): int { let Connection c = new Connection(42); return c.answer; }
",
        "complete field assignment",
    ),
    (
        "implicit val reassign",
        r"pub define class Connection as
  pub int answer: 40;
end
pub fnc main(): int { let mut Connection c = new Connection(); c.answer = 42; return c.answer; }
",
        "final class field",
    ),
    (
        "unproven branch",
        r"pub define class Connection as
  pub int answer;
  initialize(int id) -> void ::
    if id eq 0 then self.answer = id; fi
  end
end
pub fnc main(): int { let Connection c = new Connection(42); return c.answer; }
",
        "expected",
    ),
];
