//! Programs that own, share, move and drop values, with and without the address
//! and undefined behaviour sanitizers.
use crate::{
    compiler_guests::{body, c_runtime, Bench},
    require,
};
use std::{fs, path::Path};

const OWNED: &[&str] = &["--experimental-owned-int"];

/// The functions of a module, each from its `define` to its closing brace.
fn functions(ir: &str) -> Vec<&str> {
    ir.split("\ndefine ").skip(1).map(|text| text.split("\n}").next().unwrap_or(text)).collect()
}

/// An owned int is dropped once, whether it was moved on this path or not.
pub fn owned_drops(compiler: &Path, clang: &Path, root: &Path, sanitize: bool) -> Result<(), String> {
    let bench = Bench::new(compiler, clang)?.sanitized(sanitize);
    let runtime = c_runtime(root, &["NativeOwnedI64Region.c"]);
    let program = |text: &str| {
        let helpers = "fnc consume(int value): void { return; }\nfnc inspect(borrow int value): void { return; }\n";
        format!("{helpers}{}", body(text))
    };
    for text in [
        "const x: owned int = 42; return rt take x;",
        "const x: owned int = 42; return x;",
        "const x: owned int = 42; if (x eq 42) { return rt take x; } fi return x;",
        "const x: owned int = 42; if (x eq 0) { return rt take x; } fi return x;",
        "const x: owned int = 42; const y: int = rt take x; return y;",
        "const a: owned int = 20; const b: owned int = 22; return rt take a + b;",
        "const a: owned int = 20; const b: owned int = 22; return rt take a + rt take b;",
        "const a: owned int = 20; const b: owned int = 22; return a + b;",
        "const x: owned int = 42; const y: owned int = 1; if (y eq 1) { return rt take x; } fi return x;",
        "const x: owned int = 40; const y: owned int = 2; return rt take x + rt take y;",
        "const x: owned int = 42; if (1 eq 1) { consume(rt take x); } else { consume(rt take x); } fi return 42;",
    ] {
        let (ir, path) = bench.accept_with(OWNED, &program(text))?;
        require(ir.contains(".drop.if.live") && ir.contains("br i1"), format!("no conditional drop: {text}"))?;
        bench.returns_42(&path, "-O1", &runtime).map_err(|e| format!("{text}: {e}"))?;
    }
    for (text, diagnostic) in [
        ("const x: owned int = 42; const y: int = rt take x; return x;", "use of explicitly moved int"),
        ("const x: owned int = 42; return rt take x + rt take x;", "use of explicitly moved int"),
        (
            "const x: owned int = 42; if (1 eq 1) { consume(rt take x); } else { consume(0); } fi return 42;",
            "conditional CFG predecessor ownership mismatch",
        ),
        (
            "const x: owned int = 42; defer inspect(rt borrow x); return rt take x;",
            "borrow of explicitly moved int",
        ),
    ] {
        bench.refuse_with(OWNED, &program(text), 1, diagnostic)?;
    }
    bench.refuse_with(
        &["--experimental-owned-int", "--target=wasm32"],
        &body("const x: owned int = 42; return rt take x;"),
        1,
        "wasm32 native heap-owned regions are not implemented",
    )
}

/// A function with several returns has one cleanup block, not a copy for each.
pub fn single_cleanup(compiler: &Path, clang: &Path, root: &Path, sanitize: bool) -> Result<(), String> {
    let bench = Bench::new(compiler, clang)?.sanitized(sanitize);
    let mut programs = Vec::new();
    for owners in [1, 8, 64] {
        let slots: String = (0..owners).map(|i| format!("const slot{i}: owned int = {};\n", i + 1)).collect();
        let guards: String = (1000..1008).map(|n| format!("if (slot0 eq {n}) {{ return 0; }} fi\n")).collect();
        programs.push((format!("{owners} owners"), body(&format!("{slots}{guards}return 42;")), owners));
    }
    let exits: String = (35..43).map(|n| format!("if (x eq {n}) {{ return rt take x; }} fi\n")).collect();
    programs.push((
        "a move on every return".into(),
        body(&format!("const x: owned int = 42;\n{exits}return rt take x;")),
        1,
    ));
    // The second value may get the place of the first, which must not drop it.
    programs.push((
        "a place used again".into(),
        body(
            "const x: owned int = 42; const y: owned int = rt take x; \
             if (y eq 0) { return 0; } fi return rt take y;",
        ),
        2,
    ));
    // The result is read before the deferred call changes the field.
    programs.push((
        "a deferred change".into(),
        "define class Counter as\n  pub let int value = 40;\nend\n\
         fnc bump(borrow mut Counter c): void { c.value = c.value + 1; return; }\n\
         fnc snapshot(borrow mut Counter c, int mode): int {\n  defer bump(rt mut borrow c);\n  \
         if (mode eq 0) { return c.value; } fi\n  return c.value;\n}\n\
         pub fnc main(): int {\n  let mut Counter c = new Counter();\n  \
         const a: int = snapshot(rt mut borrow c, 0);\n  const b: int = snapshot(rt mut borrow c, 1);\n  \
         return a + b - 39;\n}\n"
            .into(),
        0,
    ));
    for (label, source, owners) in programs {
        let (flags, runtime) = match owners {
            0 => (&[][..], Vec::new()),
            _ => (OWNED, c_runtime(root, &["NativeOwnedI64Region.c"])),
        };
        let (ir, path) = bench.accept_with(flags, &source).map_err(|e| format!("{label}: {e}"))?;
        let cleanups: Vec<_> = functions(&ir).iter().map(|text| text.matches("exit.cleanup:").count()).collect();
        require(
            cleanups.contains(&1) && cleanups.iter().all(|count| *count <= 1),
            format!("{label}: cleanup blocks in each function: {cleanups:?}"),
        )?;
        require(ir.contains("return.snapshot.slot"), format!("{label}: the result is not saved before the cleanup"))?;
        if owners > 0 {
            let closes = ir.matches("call void @oreslang_owned_i64_region_close(").count();
            require(closes == 1, format!("{label}: {closes} closes"))?;
            // A move may drop as well, at most once for each of the nine returns.
            let drops = ir.matches("call void @oreslang_owned_i64_region_drop(").count();
            require((owners..=owners + 9).contains(&drops), format!("{label}: {drops} drops"))?;
        }
        bench.returns_42(&path, "-O1", &runtime).map_err(|e| format!("{label}: {e}"))?;
    }
    Ok(())
}

/// `is` tells two `Shared` objects apart, and nothing else can look at them.
pub fn shared_identity(compiler: &Path, clang: &Path, root: &Path, sanitize: bool) -> Result<(), String> {
    let bench = Bench::new(compiler, clang)?.sanitized(sanitize);
    let runtime = c_runtime(root, &["NativeRecordRegion.c"]);
    const WITNESS: &str = "define class Witness as final int marker = 0; end\n";
    const TWO: &str = "val Shared<Witness> a = share! new Witness(); val Shared<Witness> b = share! new Witness(); ";
    for (helpers, text) in [
        (
            "fnc same(Shared<Witness> a, Shared<Witness> b): bool { return a is b; }\n",
            "val Shared<Witness> a = share! new Witness(); val Shared<Witness> b = share! a; \
             val Shared<Witness> c = share! new Witness(); \
             if same(borrow! a, borrow! b) && !same(borrow! a, borrow! c) do return 42; fi return 1;",
        ),
        (
            "define class Decision as\n  val Shared<Witness> witness;\n  \
             pub same(Shared<Witness> expected): bool { return self.witness is expected; }\nend\n",
            &format!(
                "{TWO}val Decision decision = new Decision(share! a); \
                 if decision.same(borrow! a) && !decision.same(borrow! b) do return 42; fi return 1;"
            ),
        ),
        (
            "fnc count(Shared<Witness> x, int k): int { return k; }\n\
             fnc relay(Shared<Witness> x, int k): int { return count(borrow! x, k) + count(k: k, x: borrow! x); }\n\
             fnc look(Shared<Witness> x): void { return; }\n",
            "val Shared<Witness> a = share! new Witness(); look(borrow! a); \
             if relay(borrow! a, 11) != 22 do return 1; fi if relay(share! a, 10) != 20 do return 2; fi \
             if a is a do return 42; fi return 3;",
        ),
        (
            "",
            "val Shared<Witness> a = share! new Witness(); val Shared<Witness> alias = share! a; \
             val Shared<Witness> moved = take! a; if moved is alias do return 42; fi return 1;",
        ),
    ] {
        let (_, path) = bench.accept(&format!("{WITNESS}{helpers}{}", body(text)))?;
        for optimization in ["-O0", "-O2"] {
            bench.returns_42(&path, optimization, &runtime).map_err(|e| format!("{text}: {e}"))?;
        }
    }
    const SAME_SHARED: &str = "identity comparison requires matching Shared<T> types";
    let two = |text: &str| format!("{WITNESS}{}", body(&format!("{TWO}{text}")));
    for (source, diagnostic) in [
        (body("if 1 is 1 do return 42; fi return 0;"), SAME_SHARED),
        (two("if a eq b do return 42; fi return 0;"), "equality operand types"),
        (two("return a + 1;"), "addition operand types"),
        (two("val Shared<Witness> c = a; return 42;"), "Shared<T> owner requires explicit share! or take!"),
        (two("val Shared<Witness> c = copy! a; return 42;"), "Shared<T> aliases require share!, not copy!"),
        (format!("define class Witness as let int marker=0; end\n{}", body(&format!("{TWO}return 42;"))), "native Shared<T> requires a flat deeply frozen class"),
        (format!("{WITNESS}fnc bad(mut Shared<Witness> a): int {{return 42;}}\n{}", body("return 0;")), "native Shared<T> does not permit mutable borrowing"),
        (
            format!(
                "define class Other as final int marker=0; end\n{}",
                two("val Shared<Other> c = share! new Other(); if a is c do return 42; fi return 0;")
            ),
            SAME_SHARED,
        ),
        (two("val Shared<Witness> c = take! a; if c is a do return 42; fi return 0;"), "E_MOVED"),
        (
            format!(
                "{WITNESS}{}",
                body("val Witness owned_value = new Witness(); val Shared<Witness> a = share! owned_value; return 42;")
            ),
            "class is non-Copy",
        ),
    ] {
        bench.refuse(&source, diagnostic)?;
    }
    Ok(())
}

const OWNER: &str = "define class Owner as pub val Array<int> values; end\n";

/// `Option` and `Result` own an object, and give it away once.
pub fn owned_sums(compiler: &Path, clang: &Path, root: &Path, sanitize: bool) -> Result<(), String> {
    let bench = Bench::new(compiler, clang)?.sanitized(sanitize);
    let runtime = c_runtime(
        root,
        &["NativeIntArrayRegion.c", "NativeRecordRegion.c", "NativeOwnedNominalSum.c", "NativeStringRegion.c"],
    );
    let make = |kind: &str, absent: &str, present: &str| {
        format!(
            "fnc make(bool selected):{kind} {{\n  if !selected do return {absent}; fi\n  \
             val Array<int> values=new Array<int>(); values.add(42);\n  \
             return {present}(new Owner(take! values));\n}}\n"
        )
    };
    let make_option = make("Option<Owner>", "None", "Some");
    let option = |text: &str| format!("{OWNER}{make_option}{}", body(text));
    let library = format!("define pub module Lib as\npub {OWNER}pub {make_option}end\n");
    fs::write(bench.temp.path.join("lib.atto"), library).map_err(|e| e.to_string())?;
    for source in [
        option(
            "val Option<Owner> no=make(false); val Option<Owner> yes=make(true); val bool present=yes.is_some(); \
             val Owner owner=yes.unwrap(); if no.is_none() && present do return owner.values.get(0); fi return 1;",
        ),
        format!(
            "{OWNER}{}{}",
            make("Result<Owner,String>", "Err(\"absent\")", "Ok"),
            body(
                "val Result<Owner,String> no=make(false); val result=make(true); val bool present=result.is_ok(); \
                 val owner=result.unwrap(); if no.is_err() && present do return owner.values.get(0); fi return 1;"
            )
        ),
        format!(
            "{OWNER}{}",
            body(
                "val Array<int> values=new Array<int>(); values.add(42); val result=Some(new Owner(take! values)); \
                 val moved=take! result; val owner=moved.unwrap(); return owner.values.get(0);"
            )
        ),
        option("val owner_sum=make(true); if owner_sum.is_some() do return 42; fi return 0;"),
        option("if make(true).is_some() do return 42; fi return 0;"),
        format!(
            "define class Leaf as pub val int value; end\nfnc make():Option<Leaf> {{return Some(new Leaf(42));}}\n{}",
            body("val owner=make().unwrap(); return owner.value;")
        ),
        format!(
            "import module Lib from \"./lib.atto\";\n{}",
            body("val owner=Lib.make(true).unwrap(); return owner.values.get(0);")
        ),
    ] {
        let (_, path) = bench.accept(&source)?;
        for optimization in ["-O0", "-O2"] {
            bench.returns_42(&path, optimization, &runtime).map_err(|e| format!("{source}: {e}"))?;
        }
    }
    const NOT_LIVE: &str = "nominal sum operation requires live owned tagged value";
    for (source, diagnostic) in [
        (option("val yes=make(true); val first=yes.unwrap(); val second=yes.unwrap(); return second.values.get(0);"), NOT_LIVE),
        (option("val yes=make(true); val Option<Owner> alias=yes; return 42;"), "nominal sum owner requires a query, unwrap or explicit take!"),
        (option("val yes=make(true); val owner=yes.unwrap(); if yes.is_some() do return 42; fi return 0;"), NOT_LIVE),
        (
            format!(
                "{OWNER}define class Other as pub val int value; end\n\
                 fnc make():Option<Owner> {{return Some(new Other(42));}}\n{}",
                body("return 42;")
            ),
            "native sum compound payload requires exact declared nominal",
        ),
        (
            format!(
                "{OWNER}fnc make():Option<Owner> {{ val Array<int> data=new Array<int>(); \
                 return Some(new Owner(data)); }}\n{}",
                body("return 42;")
            ),
            "native Array<int> is non-Copy and cannot escape",
        ),
    ] {
        bench.refuse(&source, diagnostic)?;
    }
    Ok(())
}
