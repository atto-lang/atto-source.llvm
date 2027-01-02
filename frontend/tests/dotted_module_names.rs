//! File-local modules in the Rust frontend: plain and dotted names, with an
//! `as ... end` or a braced body (atto-spec import-selectors-v1).
use std::io::Write;
use std::process::{Command, Stdio};

const RUN: &str = r#"const b=[];process.stdin.on("data",c=>b.push(c)).on("end",()=>{
const {exports}=new WebAssembly.Instance(new WebAssembly.Module(Buffer.concat(b)),{});
process.stdout.write(String(exports.main()));});"#;

fn run(source: &str) -> String {
    let wasm = atto_compiler::compile(source).unwrap_or_else(|e| panic!("{source}\n{e:?}"));
    let mut node = Command::new("node").args(["-e", RUN])
        .stdin(Stdio::piped()).stdout(Stdio::piped()).spawn().expect("Node required");
    node.stdin.take().unwrap().write_all(&wasm).unwrap();
    let out = node.wait_with_output().unwrap();
    assert!(out.status.success(), "{source}");
    String::from_utf8(out.stdout).unwrap()
}
fn rejected(source: &str, code: &str) {
    match atto_compiler::compile(source) {
        Err(error) => assert_eq!(error.code, code, "{source}\n{error:?}"),
        Ok(_) => panic!("accepted: {source}"),
    }
}

#[test]
fn both_body_forms_run_for_plain_and_dotted_names() {
    for name in ["foo", "foo.bar", "foo.bar.baz", "a.b.c.d.e.f.g.h"] {
        for (open, close) in [("as", "end"), ("{", "}")] {
            for define in ["define module", "define pub module"] {
                let source = format!(
                    "{define} {name} {open}
                       fnc half(int n): int {{ if n > 1 {{ return n - 1; }} return n; }}
                       pub fnc add(int a, int b): int {{ const c = a + b; return c; }}
                     {close}
                     pub fnc main(): int {{ return {name}.add(40, 2); }}");
                assert_eq!(run(&source), "42", "{source}");
            }
        }
    }
}

#[test]
fn a_dotted_name_is_one_flat_name() {
    // No prefix has to exist, prefixes stay separate, and the longest name wins.
    assert_eq!(run("define module foo { pub fnc f(): int { return 1; } }
        define module foo.bar { pub fnc f(): int { return 10; } pub fnc baz(): int { return 100; } }
        define module foo.bar.baz as pub fnc f(): int { return 1000; } end
        define module foo_bar { pub fnc f(): int { return 10000; } }
        pub fnc main(): int { return foo.f() + foo.bar.f() + foo.bar.baz() + foo.bar.baz.f() + foo_bar.f(); }"),
        "11111");
}

#[test]
fn members_call_their_siblings_and_stay_private_outside() {
    assert_eq!(run("define module a.b as
          fnc one(): int { return 1; }
          pub fnc two(): int { return one() + a.b.one(); }
        end
        pub fnc main(): int { return a.b.two(); }"), "2");
    rejected("define module a.b { fnc one(): int { return 1; } }
        pub fnc main(): int { return a.b.one(); }", "E_PRIVATE");
}

#[test]
fn a_path_and_a_local_with_the_same_first_name_are_ambiguous() {
    let module = "define module foo.bar { pub fnc f(): int { return 42; } }";
    for body in ["fnc g(int foo): int { return foo.bar.f(); } pub fnc main(): int { return g(1); }",
                 "pub fnc main(): int { const foo = 1; return foo.bar.f() + foo; }"] {
        rejected(&format!("{module} {body}"), "E_MODULE_PATH_AMBIGUOUS");
    }
    // A function that does not use the path keeps the name.
    assert_eq!(run(&format!("{module} fnc g(int foo): int {{ return foo; }}
        pub fnc main(): int {{ return foo.bar.f() + g(0); }}")), "42");
    // The same holds for a plain name, as a local, a parameter or a field.
    let plain = "define module foo { pub fnc f(): int { return 40; } }";
    for body in ["fnc g(int foo): int { return foo.f(); } pub fnc main(): int { return g(1); }",
                 "pub fnc main(): int { const foo = 1; return foo.f() + foo; }"] {
        rejected(&format!("{plain} {body}"), "E_MODULE_PATH_AMBIGUOUS");
    }
    let free = "define class C as pub let int foo = 1; end
        fnc g(int foo): int { return foo; }
        fnc h(): int { val c = new C(); const foo = c.foo; return foo; }
        pub fnc main(): int { return foo.f() + g(1) + h(); }";
    assert_eq!(run(&format!("{plain} {free}")), "42");
}

#[test]
fn malformed_and_reserved_modules_are_rejected() {
    let main = "pub fnc main(): int { return 42; }";
    for (module, code) in [
        ("define module a.b.c.d.e.f.g.h.i { }", "E_SOURCE_LIMIT"),
        ("define module a.b { } define module a.b as end", "E_DUPLICATE"),
        ("define module a.b as }", "E_UNSUPPORTED"),
        ("define module a.b { end", "E_UNSUPPORTED"),
        ("define module a. { }", "E_SYNTAX"),
    ] {
        rejected(&format!("{module} {main}"), code);
    }
    for name in ["if", "return", "actor", "core", "alloc", "std", "main", "stdio", "foo.if", "actor.foo", "unless", "foo.ifnot"] {
        rejected(&format!("define module {name} {{ }} {main}"), "E_RESERVED");
    }
}

/// The parser treats `sync` as a word of its own, but the keyword table of spec
/// chapter 16 does not reserve it, and the shared library has a `sync` module.
#[test]
fn sync_can_name_a_module() {
    for name in ["sync", "foo.sync", "sync.foo"] {
        for (open, close) in [("as", "end"), ("{", "}")] {
            let source = format!(
                "define module {name} {open} pub fnc one(): int {{ return 42; }} {close}\n\
                 pub fnc main(): int {{ return {name}.one(); }}\n");
            assert_eq!(run(&source), "42", "{source}");
        }
    }
}
