//! Small programs compiled to LLVM IR, linked by Clang and run, and programs
//! the compiler must refuse without writing any IR.
use crate::{
    cases::{self, Program, Refused},
    require, run, run_guest, stderr, stdout, TempDir, SANITIZE,
};
use std::{
    ffi::OsStr,
    fs,
    path::{Path, PathBuf},
    process::Output,
};

pub struct Bench<'a> {
    compiler: &'a Path,
    clang: &'a Path,
    sanitize: bool,
    pub temp: TempDir,
}

impl<'a> Bench<'a> {
    pub fn new(compiler: &'a Path, clang: &'a Path) -> Result<Self, String> {
        let temp = TempDir::new("atto-compiler-guests-").map_err(|e| e.to_string())?;
        Ok(Self { compiler, clang, sanitize: false, temp })
    }

    /// Guests are built with the address and undefined behaviour sanitizers.
    pub fn sanitized(self, sanitize: bool) -> Self {
        Self { sanitize, ..self }
    }

    fn compile(&self, flags: &[&str], source: &str) -> Result<Output, String> {
        let path = self.temp.path.join("case.atto");
        fs::write(&path, source).map_err(|e| e.to_string())?;
        run(self.compiler, flags.iter().map(OsStr::new).chain([path.as_os_str()]))
    }

    /// The IR of a program the compiler accepts, and where it is stored.
    pub fn accept(&self, source: &str) -> Result<(String, PathBuf), String> {
        self.accept_with(&[], source)
    }

    pub fn accept_with(&self, flags: &[&str], source: &str) -> Result<(String, PathBuf), String> {
        let output = self.compile(flags, source)?;
        let ir = stdout(&output);
        require(
            output.status.success() && output.stderr.is_empty() && ir.starts_with("; ModuleID") && ir.contains("@main"),
            format!("refused: {}\n{source}", stderr(&output)),
        )?;
        let path = self.temp.path.join("case.ll");
        fs::write(&path, &ir).map_err(|e| e.to_string())?;
        Ok((ir, path))
    }

    /// An error that names `diagnostic`, with no IR.
    pub fn refuse(&self, source: &str, diagnostic: &str) -> Result<(), String> {
        self.refuse_with(&[], source, 1, diagnostic)
    }

    pub fn refuse_with(&self, flags: &[&str], source: &str, code: i32, diagnostic: &str) -> Result<(), String> {
        let output = self.compile(flags, source)?;
        let message = stderr(&output);
        require(
            output.status.code() == Some(code)
                && output.stdout.is_empty()
                && !message.trim().is_empty()
                && message.contains(diagnostic),
            format!("expected status {code} with {diagnostic:?}, got {output:?}\n{source}"),
        )
    }

    /// Links with extra Clang arguments and runs the guest.
    fn guest(&self, ir: &Path, optimization: &str, extra: &[String]) -> Result<Output, String> {
        let guest = self.temp.path.join("guest");
        let mut args: Vec<String> = [optimization, "-Wno-override-module"].map(String::from).to_vec();
        if self.sanitize {
            args.extend(SANITIZE.map(String::from));
        }
        args.extend(["-x", "ir"].map(String::from));
        args.push(ir.display().to_string());
        args.extend_from_slice(extra);
        args.extend(["-o".to_string(), guest.display().to_string()]);
        let linked = run(self.clang, &args)?;
        require(linked.status.success(), format!("clang {optimization}: {}", stderr(&linked)))?;
        run_guest(&guest)
    }

    /// The guest returns 42 and prints nothing.
    pub fn returns_42(&self, ir: &Path, optimization: &str, extra: &[String]) -> Result<(), String> {
        self.returns(42, ir, optimization, extra)
    }

    fn returns(&self, code: i32, ir: &Path, optimization: &str, extra: &[String]) -> Result<(), String> {
        let ran = self.guest(ir, optimization, extra)?;
        require(
            ran.status.code() == Some(code) && ran.stdout.is_empty() && ran.stderr.is_empty(),
            format!("guest {optimization}: expected {code}, got {ran:?}"),
        )
    }

    /// Compiles and runs every program of one table, and refuses every program of the other.
    fn tables(&self, code: i32, good: &[Program], bad: &[Refused], entry: &str) -> Result<(), String> {
        for (name, source) in good {
            let (_, path) = self.accept(&with_entry(source, entry)).map_err(|e| format!("{name}: {e}"))?;
            self.returns(code, &path, "-O1", &[]).map_err(|e| format!("{name}: {e}"))?;
        }
        for (name, source, diagnostic) in bad {
            self.refuse(&with_entry(source, entry), diagnostic).map_err(|e| format!("{name}: {e}"))?;
        }
        Ok(())
    }
}

#[cfg(unix)]
impl Bench<'_> {
    /// The guest is stopped by a trap instruction: SIGILL or SIGTRAP.
    fn traps(&self, ir: &Path, optimization: &str) -> Result<(), String> {
        use std::os::unix::process::ExitStatusExt;
        let ran = self.guest(ir, optimization, &[])?;
        require(matches!(ran.status.signal(), Some(4 | 5)), format!("guest {optimization}: no trap: {ran:?}"))
    }
}

pub fn body(text: &str) -> String {
    format!("pub fnc main(): int {{ {text} }}\n")
}

/// The source, with `entry` added if it has no main function.
pub fn with_entry(source: &str, entry: &str) -> String {
    if source.contains("main(") {
        source.to_string()
    } else {
        format!("{source}\n{entry}")
    }
}

/// Clang arguments that build these C files of the runtime into a guest.
pub fn c_runtime(root: &Path, files: &[&str]) -> Vec<String> {
    let sources = root.join("src/main/cpp");
    let flags = ["-x", "c", "-std=c11", "-I"].map(String::from).into_iter().chain([sources.display().to_string()]);
    flags.chain(files.iter().map(|file| sources.join("oreslang/runtime").join(file).display().to_string())).collect()
}

/// `rt fail` is gone in every spelling, also where it could never run.
pub fn removed_rt_fail(compiler: &Path, clang: &Path) -> Result<(), String> {
    let bench = Bench::new(compiler, clang)?;
    for words in ["rt fail", "rt\tfail", "rt\nfail", "rt /* outer /* nested */ */ fail", "rt // comment\n fail"] {
        for before in ["", "return 42; "] {
            bench.refuse(&body(&format!("{before}{words}(\"bad\"); return 42;")), "E_REMOVED_RT_FAIL")?;
        }
    }
    for text in [
        "/* rt fail /* nested */ */ return 42;",
        "// rt fail\n return 42;",
        "return 42; /* rt fail */",
        "val int rt_failure = 42; return rt_failure;",
    ] {
        bench.returns_42(&bench.accept(&body(text))?.1, "-O0", &[])?;
    }
    Ok(())
}

/// `if … then … elif … then … else … fi` as a value.
pub fn value_elif(compiler: &Path, clang: &Path) -> Result<(), String> {
    let bench = Bench::new(compiler, clang)?;
    let chain = |arms: usize| format!("return if false then 1 {}else 42 fi;", "elif false then 2 ".repeat(arms));
    for text in [
        "return if true then 42 elif false then 1 else 2 fi;",
        "return if false then 1 elif true then 42 else 2 fi;",
        "return if false then 1 elif false then 2 else 42 fi;",
        "return if true then if false then 1 elif true then 42 else 2 fi else 3 fi;",
        "return true ? if false then 1 elif true then 42 else 2 fi : 3;",
        "return unless true then 1 elif true then 42 else 2 fi;",
        &chain(16),
    ] {
        let (ir, path) = bench.accept(&body(text))?;
        require(ir.contains("phi i64"), format!("the arms do not meet in a phi: {text}"))?;
        for optimization in ["-O0", "-O2"] {
            bench.returns_42(&path, optimization, &[])?;
        }
    }
    for text in [
        "return if false then 1 elif true then 42 fi;",
        "return if true then 42 elif 1 then 2 else 3 fi;",
        "return if true then 42 elif false then unknown_name else 3 fi;",
        "return if true then 42 elif false then true else 3 fi;",
        "return if false then 1 elif true do 42 else 2 fi;",
        &chain(17),
    ] {
        bench.refuse(&body(text), "")?;
    }
    Ok(())
}

const BAGS: &str = "define class Bag as
  val Array<int> values;
  pub size():int { return self.values.size; }
end
define class Other as
  val Array<int> values;
end
fnc make():Bag {
  val Array<int> items = new Array<int>();
  items.add(42);
  return new Bag(items);
}
fnc scalar():int { return 42; }
";

/// Takes the object a function returns, in each spelling of take and move.
pub fn owned_factory_take(compiler: &Path, clang: &Path, root: &Path) -> Result<(), String> {
    let bench = Bench::new(compiler, clang)?;
    let runtime = c_runtime(root, &["NativeIntArrayRegion.c"]);
    let program = |text: &str| format!("{BAGS}{}", body(text));

    let mut takes: Vec<String> =
        ["make()", "take! make()", "rt take make()", "take! (make())", "move! make()"].map(String::from).to_vec();
    for word in ["take", "move"] {
        for gap in ["\t", "\n", "\r\n", "\u{b}", "\u{c}", " /* gap */ "] {
            takes.push(format!("{word}!{gap}make()"));
        }
    }
    for take in &takes {
        let again = if take.starts_with("move!") { "move!" } else { "take!" };
        let (_, ir) = bench.accept(&program(&format!(
            "let mut Bag b = {take}; let mut Bag moved = {again} b; \
             let int size = moved.size(); return size == 1 ? 42 : 7;"
        )))?;
        bench.returns_42(&ir, "-O2", &runtime)?;
    }

    for (text, diagnostic) in [
        ("let mut Other b = take! make(); return 0;", "matching nominal class result"),
        ("let mut Bag b = take! scalar(); return 0;", "matching nominal class result"),
        ("let mut Bag b = take! make(); let mut Bag c = take! b; return b.size();", "move"),
        ("let mut Bag b = move! make(); let mut Bag c = move! b; return b.size();", "move"),
        ("let mut Other b = move! make(); return 0;", "matching nominal class result"),
        ("let mut Bag b = make(); let mut Bag c = b; return b.size();", "requires explicit take!"),
        ("let mut Bag b = take! make(); let Bag alias = b; return 0;", "immutable record value"),
        // An owner inside a block ends with the block.
        ("if true; do let mut Bag b = make(); fi return b.size();", "unknown parameter 'b'"),
    ] {
        bench.refuse(&program(text), diagnostic)?;
    }
    for word in ["take", "move"] {
        for operand in [
            "!make()",
            "!/*gap*/make()",
            "!//gap\nmake()",
            "!\u{a0}make()",
            " ! make()",
            "/*gap*/! make()",
            "\n! make()",
            "!(make())",
        ] {
            let text = format!("let mut Bag b = {word}{operand}; return 0;");
            bench.refuse(&program(&text), "E_BANG_KEYWORD_WHITESPACE")?;
        }
    }
    Ok(())
}

/// Packages that depend on each other compile with one warning. A package that
/// depends on itself, and one name in two folders, stay errors.
pub fn package_cycles(compiler: &Path, clang: &Path) -> Result<(), String> {
    let bench = Bench::new(compiler, clang)?;
    let root = &bench.temp.path;
    let write = |path: &str, text: &str| -> Result<PathBuf, String> {
        let path = root.join(path);
        fs::create_dir_all(path.parent().unwrap_or(root)).map_err(|e| e.to_string())?;
        fs::write(&path, text).map_err(|e| e.to_string())?;
        Ok(path)
    };
    let package = |name: &str, needs: &[(&str, &str)], namespace: &str, file: &str| {
        let needs: String =
            needs.iter().map(|(name, folder)| format!("\"@acme.demo.{name}\" = {{ path = \"../{folder}\" }}\n")).collect();
        format!(
            "[package]\nname = \"@acme.demo.{name}\"\nversion = \"1.0.0\"\n[dependencies]\n{needs}\
             [namespaces]\n{namespace} = \"{file}\"\n[exports]\n{namespace} = \"{namespace}\"\n"
        )
    };
    write("app/.atto.pkg.toml", &package("app", &[("lib", "lib")], "base", "base.atto"))?;
    // The library uses a file of the app that imports nothing, so only the packages form a cycle.
    write("app/base.atto", "namespace base; define pub module Base as pub fnc next(int n):int{return n+1;} end")?;
    // The library's own file with the same path must not take its place.
    write("lib/base.atto", "namespace base; define pub module Base as pub fnc next(int n):int{return n+900;} end")?;
    let entry = write(
        "app/main.atto",
        "import module Lib from pkg \"@acme.demo.lib/lib\"; pub fnc main():int{return Lib.answer(20);}",
    )?;
    write(
        "lib/lib.atto",
        "namespace lib; import module Base from pkg \"@acme.demo.app/base\"; \
         define pub module Lib as pub fnc answer(int n):int{return Base.next(n)*2;} end",
    )?;
    write("copy/.atto.pkg.toml", &package("app", &[], "base", "base.atto"))?;

    write("lib/.atto.pkg.toml", &package("lib", &[("app", "app")], "lib", "lib.atto"))?;
    let accepted = run(compiler, [&entry])?;
    let warned = stderr(&accepted);
    let warned: Vec<_> = warned.lines().filter(|line| line.contains("W_PACKAGE_CYCLE")).collect();
    require(
        accepted.status.success()
            && warned
                == ["warning: W_PACKAGE_CYCLE: @acme.demo.app -> @acme.demo.lib -> @acme.demo.app; \
                     packages that depend on each other cannot be published"],
        format!("packages that depend on each other: {}", stderr(&accepted)),
    )?;
    let ir = write("cycle.ll", &stdout(&accepted))?;
    bench.returns_42(&ir, "-O0", &[])?;

    for (needs, diagnostic) in [
        (("lib", "lib"), "E_PACKAGE_CYCLE: '@acme.demo.lib' depends on itself"),
        (("app", "copy"), "E_PACKAGE_DUPLICATE"),
    ] {
        write("lib/.atto.pkg.toml", &package("lib", &[needs], "lib", "lib.atto"))?;
        let refused = run(compiler, [&entry])?;
        require(
            matches!(refused.status.code(), Some(1..=127))
                && stdout(&refused).trim().is_empty()
                && stderr(&refused).contains(diagnostic),
            format!("expected {diagnostic}: {refused:?}"),
        )?;
    }

    // The language asks for 64 packages; 128 is the limit here, also in one long ring.
    for (count, diagnostic) in [(64, "W_PACKAGE_CYCLE"), (128, "W_PACKAGE_CYCLE"), (129, "E_PACKAGE_LIMIT")] {
        for at in 0..count {
            let next = (at + 1) % count;
            write(
                &format!("ring{count}/p{at}/.atto.pkg.toml"),
                &package(&format!("p{at}"), &[(&format!("p{next}"), &format!("p{next}"))], "m", "m.atto"),
            )?;
        }
        write(
            &format!("ring{count}/p1/m.atto"),
            "namespace m; define pub module M as pub fnc n():int{return 42;} end",
        )?;
        let entry = write(
            &format!("ring{count}/p0/main.atto"),
            "import module M from pkg \"@acme.demo.p1/m\"; pub fnc main():int{return M.n();}",
        )?;
        let built = run(compiler, [&entry])?;
        require(
            built.status.success() == (diagnostic == "W_PACKAGE_CYCLE")
                && stderr(&built).matches(diagnostic).count() == 1,
            format!("a ring of {count} packages: {}", stderr(&built)),
        )?;
    }
    Ok(())
}

/// Each way out of a function runs the one shared cleanup: a region drop and close.
pub fn guarded_drops(compiler: &Path, clang: &Path, root: &Path) -> Result<(), String> {
    let bench = Bench::new(compiler, clang)?;
    let runtime = c_runtime(root, &["NativeOwnedI64Region.c"]);
    for guards in [1, 2, 4, 8] {
        // The first guard is taken, or none is.
        for chosen in [0, guards] {
            let tests: String = (0..guards)
                .map(|i| format!("  if (p.a eq {}) {{ return p.b; }} fi\n", if i == chosen { 7 } else { 100 + i }))
                .collect();
            let source = format!(
                "define class Pair as\n  pub let int a = 7;\n  pub let int b = 42;\nend\n\
                 pub fnc main(): int {{\n  const owned_value: owned int = 1;\n  let Pair p = new Pair();\n\
                 {tests}  return owned_value + 41;\n}}\n"
            );
            let label = format!("{guards} guards, guard {chosen} taken");
            let (ir, path) =
                bench.accept_with(&["--experimental-owned-int"], &source).map_err(|e| format!("{label}: {e}"))?;
            for once in [
                "exit.cleanup:",
                "call void @oreslang_owned_i64_region_drop(",
                "call void @oreslang_owned_i64_region_close(",
            ] {
                let found = ir.matches(once).count();
                require(found == 1, format!("{label}: {once:?} is there {found} times"))?;
            }
            require(ir.contains("call void @llvm.lifetime.end"), format!("{label}: the class is not cleaned up"))?;
            require(!ir.contains("gc.statepoint") && !ir.contains("gc.root"), format!("{label}: uses a tracing GC"))?;
            bench.returns_42(&path, "-O1", &runtime).map_err(|e| format!("{label}: {e}"))?;
        }
    }
    Ok(())
}

/// Borrows of single class fields.
pub fn field_borrows(compiler: &Path, clang: &Path, fixtures: &Path) -> Result<(), String> {
    let bench = Bench::new(compiler, clang)?;
    let read = |name: &str| {
        let path = fixtures.join(format!("class-projection-{name}.ores"));
        fs::read_to_string(&path).map_err(|e| format!("{}: {e}", path.display()))
    };
    for name in ["shared-native", "exclusive-native", "shared-reborrow-native", "two-shared-native"] {
        let (ir, path) = bench.accept(&read(name)?)?;
        require(
            !ir.contains("oreslang_owned_i64_region_") && !ir.contains("gc.statepoint"),
            format!("{name}: a borrow must not need the heap or a tracing GC"),
        )?;
        bench.returns_42(&path, "-O1", &[]).map_err(|e| format!("{name}: {e}"))?;
    }
    for (name, diagnostic) in [
        ("overlap-reject", "conflicting active native borrow"),
        ("immutable-mut-reject", "cannot mutably borrow immutable owner"),
        ("moved-field-reject", "cannot borrow a moved class field"),
        ("private-reject", "private class field"),
        ("type-mismatch-reject", "borrowed argument type mismatch"),
        ("whole-object-conflict-reject", "conflicting active native borrow"),
    ] {
        bench.refuse(&read(name)?, diagnostic).map_err(|e| format!("{name}: {e}"))?;
    }
    Ok(())
}

/// `|>` and `<|`, which do not mix, and `pipe`/`rpipe`, which need actors.
pub fn pipe_directions(compiler: &Path, clang: &Path) -> Result<(), String> {
    let bench = Bench::new(compiler, clang)?;
    const STEPS: &str = "fnc add_three(int x):int{return x+3;}\nfnc twice(int x):int{return x*2;}\n";
    const SAME: &str = "fnc f(int x):int{return x;}\n";
    for source in [
        format!("{STEPS}pub fnc main():int{{return 18 |> add_three |> twice;}}\n"),
        format!("{STEPS}pub fnc main():int{{return twice <| add_three <| 18;}}\n"),
        "fnc add(int x,int y):int{return x+y;}\npub fnc main():int{return add(2) <| 40;}\n".to_string(),
    ] {
        bench.returns_42(&bench.accept(&source)?.1, "-O0", &[])?;
    }
    for (source, diagnostic) in [
        (format!("{SAME}pub fnc main():int{{return 41 |> f <| 42;}}"), "E_PIPE_DIRECTION"),
        (format!("{SAME}pub fnc main():int{{return f <| 41 |> f;}}"), "E_PIPE_DIRECTION"),
        ("pub fnc main():int{return 41 pipe 42;}".into(), "NATIVE_ACTOR_PIPE_UNSUPPORTED"),
        ("pub fnc main():int{return 42 rpipe 41;}".into(), "NATIVE_ACTOR_PIPE_UNSUPPORTED"),
        (
            "pub fnc main():int{ (let results: Stream<int> = Stream.buffered<int>(64)) rpipe readable;return 0;}".into(),
            "",
        ),
        ("pub fnc main():int{val x = trap panic Error(\"panic\");return 0;}".into(), ""),
        ("pub fnc main():int{return 41 pipe 42 rpipe 43;}".into(), ""),
        (format!("{SAME}pub fnc main():int{{return f <| ;}}"), ""),
    ] {
        bench.refuse(&source, diagnostic)?;
    }
    Ok(())
}

#[cfg(unix)]
/// `do match` and `do switch` evaluate their subject once, and always.
pub fn procedural_dispatch(compiler: &Path, clang: &Path) -> Result<(), String> {
    let bench = Bench::new(compiler, clang)?;
    const ARMS: &str = "on 0 -> { return 0; } on 42 -> { return 42; } on _ -> { return 99; } end; return 0;";
    let choose = |text: &str, argument: &str| {
        format!("fnc choose(int v): int {{ {text} }} pub fnc main(): int {{ return choose({argument}); }}\n")
    };
    for text in [
        format!("const int v = 7; do match |v * 6| over {ARMS}"),
        "do switch |6 * 7| over case 1 -> { return 1; } case 42 -> { return 42; } \
         default -> { return 99; } end; return 0;"
            .to_string(),
        "do match |6 * 7| over on _ -> { return 42; } end; return 0;".to_string(),
        "let int n = 0; do switch |true| over case true -> { set n <- 42; } default -> { set n <- 99; } end; return n;".to_string(),
    ] {
        bench.returns_42(&bench.accept(&body(&text))?.1, "-O0", &[])?;
    }
    for (source, diagnostic) in [
        (body("do match |missing_subject| over on _ -> { return 42; } end; return 0;"), "unknown parameter"),
        (
            body("do match |7| over on _ -> { return 42; } on 7 -> { return 1; } end; return 0;"),
            "native delimited match fallback must be last",
        ),
        (
            format!(
                "fnc subject(): int {{ return 7; }} {}",
                body("do match |subject()| over on _ -> { return 42; } end; return 0;")
            ),
            "native procedural dispatch subject must be a replay-safe scalar expression",
        ),
    ] {
        bench.refuse(&source, diagnostic)?;
    }

    let (ir, path) = bench.accept(&choose(&format!("do match |v * 6| over {ARMS}"), "7"))?;
    let products =
        ir.lines().filter(|line| line.contains("call ") && line.contains("@llvm.smul.with.overflow.i64(")).count();
    require(products == 1, format!("the subject is multiplied {products} times"))?;
    for optimization in ["-O0", "-O2"] {
        bench.returns_42(&path, optimization, &[])?;
    }
    // A subject that overflows stops the program, even if only `default` is there.
    let source =
        choose("do switch |v * 6| over default -> { return 42; } end; return 0;", "9223372036854775807");
    let (_, path) = bench.accept(&source)?;
    for optimization in ["-O0", "-O2"] {
        bench.traps(&path, optimization)?;
    }
    Ok(())
}

/// A module with contracts runs through the process entry point.
pub fn module_contract(compiler: &Path, clang: &Path, fixtures: &Path) -> Result<(), String> {
    let bench = Bench::new(compiler, clang)?;
    let path = fixtures.join("native-contract-i64-valid.ores");
    let source = fs::read_to_string(&path).map_err(|e| format!("{}: {e}", path.display()))?;
    let (ir, path) = bench.accept(&source)?;
    require(ir.contains("define i32 @main()"), "there is no i32 process entry point")?;
    bench.returns_42(&path, "-O0", &[])
}

/// A compiled scalar loop cooperates with the real carrier.
pub fn scalar_carrier(compiler: &Path, clangxx: &Path, root: &Path) -> Result<(), String> {
    let bench = Bench::new(compiler, clangxx)?;
    let fixture = root.join("tests/fixtures/native-rt-scalar-step-positive.ores");
    let compiled = run(compiler, ["--experimental-rt-scalar-loop".as_ref(), fixture.as_os_str()])?;
    let ir = stdout(&compiled);
    require(
        compiled.status.success() && ir.contains("define i32 @oreslang_rt_scalar_frame_step"),
        format!("the scalar loop did not compile: {}", stderr(&compiled)),
    )?;
    let (module, program) = (bench.temp.path.join("loop.ll"), bench.temp.path.join("carrier"));
    fs::write(&module, ir).map_err(|e| e.to_string())?;
    let sources = root.join("src/main/cpp");
    for optimization in [&["-O2"][..], &["-O3", "-DNDEBUG"]] {
        let mut args: Vec<String> = [
            "-std=c++17",
            "-Wall",
            "-Wextra",
            "-Wpedantic",
            "-Werror",
            "-Wno-error=override-module",
            "-pthread",
        ]
        .iter()
        .chain(optimization)
        .map(|flag| flag.to_string())
        .collect();
        args.extend(["-I".to_string(), sources.display().to_string()]);
        for file in [
            root.join("tests/native_rt_scalar_carrier_aot_test.cpp"),
            sources.join("oreslang/runtime/HungryCarrier.cpp"),
            sources.join("oreslang/runtime/ParkingSignal.cpp"),
        ] {
            args.push(file.display().to_string());
        }
        args.extend(["-x".to_string(), "ir".to_string(), module.display().to_string()]);
        args.extend(["-o".to_string(), program.display().to_string()]);
        let linked = run(clangxx, &args)?;
        require(linked.status.success(), format!("{optimization:?}: {}", stderr(&linked)))?;
        let ran = run(&program, std::iter::empty::<&str>())?;
        require(
            ran.status.success() && stdout(&ran).contains("NATIVE_COMPILED_SCALAR_CARRIER_COOPERATE_PASS"),
            format!("{optimization:?}: {ran:?}"),
        )?;
    }
    Ok(())
}

/// The tables of programs that need nothing but Clang.
pub fn case_table(table: &str, compiler: &Path, clang: &Path) -> Result<(), String> {
    let bench = Bench::new(compiler, clang)?;
    match table {
        "initializers" => bench.tables(42, cases::INITIALIZERS, cases::BAD_INITIALIZERS, ""),
        "parameters" => bench.tables(42, cases::PARAMETERS, cases::BAD_PARAMETERS, ""),
        "class-fields" => bench.tables(42, cases::FIELDS, cases::BAD_FIELDS, cases::RETURNS_0),
        _ => Err(format!("unknown table {table:?}")),
    }
}

/// `declare type` and `define type` of complete scalar types.
pub fn declared_types(compiler: &Path, clang: &Path, fixture: &Path) -> Result<(), String> {
    let bench = Bench::new(compiler, clang)?;
    const ENTRY: &str = "pub fnc main(): int { return 7; }\n";
    let chain = fs::read_to_string(fixture).map_err(|e| format!("{}: {e}", fixture.display()))?;
    let (_, path) = bench.accept(&chain)?;
    bench.returns(7, &path, "-O1", &[])?;
    bench.tables(7, cases::TYPES, cases::BAD_TYPES, ENTRY)
}

/// Programs cannot reach files, the network or processes, and no flag allows it.
pub fn host_permissions(compiler: &Path, clang: &Path) -> Result<(), String> {
    let bench = Bench::new(compiler, clang)?;
    let plain = body("return 7;");
    bench.returns(7, &bench.accept(&plain)?.1, "-O0", &[])?;
    for (name, arguments) in [
        ("read_file", r#""/etc/passwd""#),
        ("write_file", r#""/tmp/atto-forbidden", "x""#),
        ("connect_tcp", r#""127.0.0.1:443""#),
        ("get_env", r#""PATH""#),
        ("spawn_process", r#""sh""#),
        ("load_native_library", r#""/tmp/unknown.so""#),
        ("load_module", r#""/tmp/foreign.atto""#),
    ] {
        let diagnostic = format!("'{name}': unknown function");
        bench.refuse(&body(&format!("return {name}({arguments});")), &diagnostic)?;
    }
    for flag in ["--allow-all", "--allow-read=/etc/passwd", "--allow-net=127.0.0.1:443", "--allow-ffi=/tmp/unknown.so"] {
        bench.refuse_with(&[flag], &plain, 2, "unrecognized or duplicate option")?;
    }
    Ok(())
}

/// With `--bounded-guest-recursion` the 65th nested call ends the program with 75.
pub fn call_depth(compiler: &Path, clang: &Path) -> Result<(), String> {
    let bench = Bench::new(compiler, clang)?;
    const BOUNDED: &[&str] = &["--bounded-guest-recursion"];
    const COUNT: &str = "fnc count(int n): int { return n == 0 ? 0 : 1 + count(n - 1); }\n";
    let program = |functions: &str, result: &str| format!("{functions}{}", body(&format!("return {result};")));
    let chain = |length: usize| {
        let links: String = (1..length).map(|i| format!("fnc f{}(): int {{ return f{i}(); }}\n", i - 1)).collect();
        program(&format!("{links}fnc f{}(): int {{ return 42; }}\n", length - 1), "f0()")
    };
    // The last column: the module has to count its calls.
    for (source, code, counted) in [
        (program("", "42"), 42, false),
        (program("fnc down(int n): int { return 1 + down(n - 1); }\n", "down(100000)"), 75, true),
        (
            program(
                "fnc left(int n): int { return 1 + right(n - 1); }\n\
                 fnc right(int n): int { return 1 + left(n - 1); }\n",
                "left(100000)",
            ),
            75,
            true,
        ),
        (program("fnc down(int n): int { return down(n - 1); }\n", "down(100000)"), 75, true),
        // The addition would overflow, but it is never reached.
        (
            program("fnc down(int n): int { return 9223372036854775807 + down(n - 1); }\n", "down(100000)"),
            75,
            true,
        ),
        (program("fnc f(int n): int { return f(n - 1) + f(n - 1); }\n", "f(100000)"), 75, true),
        (program(COUNT, "count(20)"), 20, true),
        (program(COUNT, "count(62)"), 62, true),
        (program(COUNT, "count(63)"), 75, true),
        (program("fnc step(int n): int { return n == 0 ? 42 : step(n - 1); }\n", "step(0)"), 42, true),
        (program(COUNT, "42"), 42, true),
        (program("fnc unused(int n): int { return unused(n - 1); }\n", "42"), 42, true),
        (chain(63), 42, false),
        (
            program("fnc f(): int { return 41; }\nfnc f(int value): int { return value + 1; }\n", "f(f())"),
            42,
            false,
        ),
    ] {
        let (ir, path) = bench.accept_with(BOUNDED, &source)?;
        require(
            !counted || ir.contains("__atto_guest_depth") && ir.contains("__atto_guest_exhausted"),
            format!("calls are not counted:\n{source}"),
        )?;
        for optimization in ["-O0", "-O2"] {
            bench.returns(code, &path, optimization, &[]).map_err(|e| format!("{e}\n{source}"))?;
            // The limit comes from the program, so a small stack changes nothing.
            if code == 75 && cfg!(target_os = "linux") {
                let guest = bench.temp.path.join("guest");
                let small = format!("ulimit -s 1024 && exec '{}'", guest.display());
                let ran = run(Path::new("/bin/sh"), ["-c", &small])?;
                require(
                    ran.status.code() == Some(75) && ran.stdout.is_empty() && ran.stderr.is_empty(),
                    format!("with a 1 MiB stack {optimization}: {ran:?}\n{source}"),
                )?;
            }
        }
    }
    for (source, diagnostic) in [
        (chain(64), "native guest call depth budget exceeded"),
        (
            "pub fnc down(int n): int { return down(n - 1); }\npub fnc main(): int { return down(100000); }\n".into(),
            "native bounded recursion rejects exported helper ABI entry",
        ),
        (
            program(
                "fnc wide(int a,int b,int c,int d,int e,int f,int g,int h,int i): int \
                 { return wide(a,b,c,d,e,f,g,h,i); }\n",
                "wide(1,2,3,4,5,6,7,8,9)",
            ),
            "native bounded recursion per-frame parameter budget exceeded",
        ),
    ] {
        bench.refuse_with(BOUNDED, &source, 1, diagnostic)?;
    }
    // Without the flag there is no such limit.
    let (ir, path) = bench.accept(&program(COUNT, "count(200)"))?;
    require(!ir.contains("__atto_guest_depth"), "calls are counted without the flag")?;
    bench.returns(200, &path, "-O0", &[])
}

/// A compiled loop stops and goes on again, alone and for two actors on one carrier.
pub fn resumed_loop(compiler: &Path, clang: &Path, clangxx: &Path, root: &Path) -> Result<(), String> {
    let temp = TempDir::new("atto-resumed-loop-").map_err(|e| e.to_string())?;
    let sources = root.join("src/main/cpp");
    let build = |tool: &Path, flags: &[&str], inputs: &[PathBuf], output: &str| -> Result<PathBuf, String> {
        let output = temp.path.join(output);
        let mut args: Vec<_> = flags.iter().map(Into::into).collect::<Vec<std::ffi::OsString>>();
        args.extend(["-I".into(), sources.clone().into_os_string()]);
        args.extend(inputs.iter().map(|path| path.clone().into_os_string()));
        args.extend(["-o".into(), output.clone().into_os_string()]);
        let built = run(tool, &args)?;
        require(built.status.success(), format!("{}: {}", output.display(), stderr(&built)))?;
        Ok(output)
    };
    let compile = |fixture: &str| run(compiler, [root.join(format!("tests/fixtures/native-rt-aot-{fixture}.ores"))]);
    let object = |fixture: &str| -> Result<(String, PathBuf), String> {
        let compiled = compile(fixture)?;
        require(compiled.status.success(), format!("{fixture}: {}", stderr(&compiled)))?;
        let module = temp.path.join(format!("{fixture}.ll"));
        fs::write(&module, &compiled.stdout).map_err(|e| e.to_string())?;
        let object = build(clang, &["-O3", "-x", "ir", "-c"], &[module], &format!("{fixture}.o"))?;
        Ok((stdout(&compiled), object))
    };
    const STRICT: [&str; 7] = ["-DNDEBUG", "-pthread", "-Wall", "-Wextra", "-Wpedantic", "-Werror", "-O3"];
    let check = |driver: &str, objects: &[PathBuf], passed: &str| -> Result<(), String> {
        let flags = [&["-std=c++17"][..], &STRICT].concat();
        let inputs = [&[root.join("tests").join(driver)], objects].concat();
        let ran = run_guest(&build(clangxx, &flags, &inputs, "program")?)?;
        require(ran.status.success() && stdout(&ran).contains(passed), format!("{driver}: {ran:?}"))
    };

    let (ir, counter) = object("counter")?;
    for name in ["resume", "init", "cancel"] {
        let function = format!("define i32 @oreslang_rt_spin_{name}(");
        require(ir.contains(&function), format!("the IR lacks {function:?}"))?;
    }
    for text in ["define i32 @main(", "oreslang_source_actor_"] {
        require(!ir.contains(text), format!("the IR must not have {text:?}"))?;
    }
    let refused = compile("bad-update")?;
    require(
        refused.status.code() == Some(1)
            && refused.stdout.is_empty()
            && stderr(&refused).contains("first AOT continuation supports only increment by one"),
        format!("another step than one: {refused:?}"),
    )?;

    let scheduler = [&["-std=c11", "-c"][..], &STRICT].concat();
    let scheduler =
        build(clang, &scheduler, &[sources.join("oreslang/runtime/NativeActorScheduler.c")], "scheduler.o")?;
    let (_, overflow) = object("overflow")?;
    check("native_aot_scalar_while_harness.cpp", &[counter.clone()], "AOT_SOURCE_SCALAR_LOOP_RESUMPTION_PASS")?;
    let passed = "AOT_NATIVE_ONE_CARRIER_TWO_ACTOR_FAIRNESS_PASS";
    check("native_aot_scalar_while_carrier.cpp", &[counter, scheduler], passed)?;
    check("native_aot_scalar_while_overflow.cpp", &[overflow], "AOT_I64_OVERFLOW_PARITY_PASS")
}
