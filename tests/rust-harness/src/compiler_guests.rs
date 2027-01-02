//! Small programs compiled to LLVM IR, linked by Clang and run, and programs
//! the compiler must refuse without writing any IR.
use crate::{require, run, stderr, stdout, TempDir};
use std::{
    fs,
    path::{Path, PathBuf},
    process::Output,
};

struct Bench<'a> {
    compiler: &'a Path,
    clang: &'a Path,
    temp: TempDir,
}

impl<'a> Bench<'a> {
    fn new(compiler: &'a Path, clang: &'a Path) -> Result<Self, String> {
        let temp = TempDir::new("atto-compiler-guests-").map_err(|e| e.to_string())?;
        Ok(Self { compiler, clang, temp })
    }

    fn compile(&self, source: &str) -> Result<Output, String> {
        let path = self.temp.path.join("case.atto");
        fs::write(&path, source).map_err(|e| e.to_string())?;
        run(self.compiler, [&path])
    }

    /// The IR of a program the compiler accepts, and where it is stored.
    fn accept(&self, source: &str) -> Result<(String, PathBuf), String> {
        let output = self.compile(source)?;
        let ir = stdout(&output);
        require(
            output.status.success() && ir.contains("@main"),
            format!("refused: {}\n{source}", stderr(&output)),
        )?;
        let path = self.temp.path.join("case.ll");
        fs::write(&path, &ir).map_err(|e| e.to_string())?;
        Ok((ir, path))
    }

    /// An ordinary error exit that names `diagnostic`, with no IR.
    fn refuse(&self, source: &str, diagnostic: &str) -> Result<(), String> {
        let output = self.compile(source)?;
        let message = stderr(&output);
        require(
            matches!(output.status.code(), Some(1..=127))
                && stdout(&output).trim().is_empty()
                && !message.is_empty()
                && message.contains(diagnostic),
            format!("expected a refusal with {diagnostic:?}, got {output:?}\n{source}"),
        )
    }

    /// Links with extra Clang arguments; the guest must return 42 silently.
    fn returns_42(&self, ir: &Path, optimization: &str, extra: &[String]) -> Result<(), String> {
        let guest = self.temp.path.join("guest");
        let mut args: Vec<String> = [optimization, "-Wno-override-module", "-x", "ir"].map(String::from).to_vec();
        args.push(ir.display().to_string());
        args.extend_from_slice(extra);
        args.extend(["-o".to_string(), guest.display().to_string()]);
        let linked = run(self.clang, &args)?;
        require(linked.status.success(), format!("clang {optimization}: {}", stderr(&linked)))?;
        let ran = run(&guest, std::iter::empty::<&str>())?;
        require(
            ran.status.code() == Some(42) && ran.stdout.is_empty() && ran.stderr.is_empty(),
            format!("guest {optimization}: {ran:?}"),
        )
    }
}

fn body(text: &str) -> String {
    format!("pub fnc main(): int {{ {text} }}\n")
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
    let sources = root.join("src/main/cpp");
    let runtime = ["-x", "c"].map(String::from).into_iter().chain([
        sources.join("oreslang/runtime/NativeIntArrayRegion.c").display().to_string(),
        "-I".to_string(),
        sources.display().to_string(),
    ]);
    let runtime: Vec<String> = runtime.collect();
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
    // The library uses a file of the app that imports nothing: files may not form a cycle.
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
