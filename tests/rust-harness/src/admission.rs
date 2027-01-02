//! What the compiler accepts and what it must refuse. Nothing here runs a guest.
//!
//! Every program is compiled in a directory of its own. Whatever the outcome,
//! the compiler must leave the source alone and create no other file there.
use crate::{
    cases::{self, Refused},
    compiler_guests::with_entry,
    require, stderr, stdout, TempDir,
};
use std::{
    cell::Cell,
    fs,
    path::{Path, PathBuf},
    process::{Command, Output},
};

const CONTROL: &str = "pub fnc main(): int { return 42; }\n";
const GUEST_MAIN: &str = "define i64 @__oreslang_guest_main(";
const WASM32: &str = "target triple = \"wasm32-unknown-unknown\"";

struct Gate {
    compiler: PathBuf,
    temp: TempDir,
    next: Cell<usize>,
}

impl Gate {
    fn new(compiler: &Path) -> Result<Self, String> {
        let compiler = compiler.canonicalize().map_err(|e| format!("{}: {e}", compiler.display()))?;
        let temp = TempDir::new("atto-admission-").map_err(|e| e.to_string())?;
        Ok(Self { compiler, temp, next: Cell::new(0) })
    }

    /// Runs the compiler on a path that is already there, or deliberately is not.
    fn on_path(&self, flags: &[&str], path: &Path) -> Result<Output, String> {
        Command::new(&self.compiler)
            .args(flags)
            .arg(path)
            .current_dir(&self.temp.path)
            .output()
            .map_err(|e| format!("{}: {e}", self.compiler.display()))
    }

    /// Compiles `source` from a new directory and looks at what is left there.
    fn on_source(&self, flags: &[&str], source: &str) -> Result<Output, String> {
        let number = self.next.replace(self.next.get() + 1);
        let folder = self.temp.path.join(format!("case-{number}"));
        fs::create_dir(&folder).map_err(|e| e.to_string())?;
        let path = folder.join("input.atto");
        fs::write(&path, source).map_err(|e| e.to_string())?;
        let output = Command::new(&self.compiler)
            .args(flags)
            .arg(&path)
            .current_dir(&folder)
            .output()
            .map_err(|e| format!("{}: {e}", self.compiler.display()))?;
        let mut left = Vec::new();
        for entry in fs::read_dir(&folder).map_err(|e| e.to_string())? {
            left.push(entry.map_err(|e| e.to_string())?.file_name().to_string_lossy().into_owned());
        }
        require(left == ["input.atto"], format!("the compiler left files behind: {left:?}"))?;
        let after = fs::read(&path).map_err(|e| e.to_string())?;
        require(after == source.as_bytes(), "the compiler changed its source file")?;
        Ok(output)
    }

    fn accepts(&self, label: &str, flags: &[&str], source: &str, wanted: &[&str]) -> Result<String, String> {
        accepted(label, &self.on_source(flags, source).map_err(|e| format!("{label}: {e}"))?, wanted)
    }

    fn refuses(&self, label: &str, flags: &[&str], source: &str, code: i32, wanted: &[&str]) -> Result<(), String> {
        refused(label, &self.on_source(flags, source).map_err(|e| format!("{label}: {e}"))?, code, wanted)
    }
}

/// Success with IR that contains every `wanted` text.
fn accepted(label: &str, output: &Output, wanted: &[&str]) -> Result<String, String> {
    let ir = stdout(output);
    require(
        output.status.success() && ir.contains("define "),
        format!("{label}: must compile, got {}: {}", output.status, stderr(output)),
    )?;
    for text in wanted {
        require(ir.contains(text), format!("{label}: the IR lacks {text:?}"))?;
    }
    Ok(ir)
}

/// Exactly `code`, not a byte on stdout, and a diagnostic with every `wanted` text.
fn refused(label: &str, output: &Output, code: i32, wanted: &[&str]) -> Result<(), String> {
    let message = stderr(output);
    require(
        output.status.code() == Some(code)
            && output.stdout.is_empty()
            && !message.trim().is_empty()
            && wanted.iter().all(|text| message.contains(text)),
        format!("{label}: must be refused with status {code} and {wanted:?}, got {output:?}"),
    )
}

/// A JSON object of strings, as the shared case files are. Refuses repeated names.
fn string_object(text: &str) -> Result<Vec<(String, String)>, String> {
    fn string(rest: &mut std::str::Chars) -> Result<String, String> {
        let mut value = String::new();
        loop {
            match rest.next().ok_or("unterminated string")? {
                '"' => return Ok(value),
                '\\' => value.push(match rest.next() {
                    Some('n') => '\n',
                    Some('t') => '\t',
                    Some('r') => '\r',
                    Some(c @ ('"' | '\\' | '/')) => c,
                    other => return Err(format!("unsupported escape {other:?}")),
                }),
                c => value.push(c),
            }
        }
    }
    fn expect(rest: &mut std::str::Chars, wanted: char) -> Result<(), String> {
        match rest.find(|c| !c.is_whitespace()) {
            Some(c) if c == wanted => Ok(()),
            other => Err(format!("expected {wanted:?}, got {other:?}")),
        }
    }
    let mut rest = text.chars();
    let mut pairs: Vec<(String, String)> = Vec::new();
    expect(&mut rest, '{')?;
    loop {
        expect(&mut rest, '"')?;
        let name = string(&mut rest)?;
        expect(&mut rest, ':')?;
        expect(&mut rest, '"')?;
        let value = string(&mut rest)?;
        require(pairs.iter().all(|(known, _)| *known != name), format!("{name:?} is there twice"))?;
        pairs.push((name, value));
        match rest.find(|c| !c.is_whitespace()) {
            Some(',') => {}
            Some('}') => break,
            other => return Err(format!("expected ',' or '}}', got {other:?}")),
        }
    }
    require(rest.as_str().trim().is_empty(), "text after the object")?;
    Ok(pairs)
}

fn read_cases(path: &Path) -> Result<Vec<(String, String)>, String> {
    let text = fs::read_to_string(path).map_err(|e| format!("{}: {e}", path.display()))?;
    string_object(&text).map_err(|e| format!("{}: {e}", path.display()))
}

/// Android API 24 takes scalar functions only, under its exact triple.
pub fn android_target(compiler: &Path, fixture: &Path) -> Result<(), String> {
    let gate = Gate::new(compiler)?;
    const TARGET: &str = "--target=aarch64-unknown-linux-android24";
    accepted(
        "android",
        &gate.on_path(&[TARGET], fixture)?,
        &[
            "target triple = \"aarch64-unknown-linux-android24\"",
            "target datalayout = \"e-m:e-p270:32:32-p271:32:32-p272:64:64-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128-Fn32\"",
            "define i64 @android_step(i64",
        ],
    )?;
    for target in ["--target=aarch64-linux-android", "--target=aarch64-unknown-linux-android23"] {
        refused(target, &gate.on_path(&[target], fixture)?, 2, &["unknown target triple"])?;
    }
    for (label, source) in [
        ("main", CONTROL),
        ("bool parameter", "pub fnc f(bool flag): int { return 1; }"),
        ("local", "pub fnc f(int x): int { val int y = x; return y; }"),
        ("class", "define class A as\n  pub let int x = 1;\nend\npub fnc f(int x): int { return x; }"),
    ] {
        gate.refuses(label, &[TARGET], source, 1, &["android aarch64"])?;
    }
    Ok(())
}

/// The target switch: wasm32, the host, the Linux cross targets and nothing else.
pub fn wasm32_target(compiler: &Path, fixture: &Path) -> Result<(), String> {
    let gate = Gate::new(compiler)?;
    let native = accepted("native", &gate.on_path(&[], fixture)?, &[])?;
    require(!native.contains(WASM32), "the default target is wasm32")?;
    let layout = "target datalayout = \"e-m:e-p:32:32-i64:64-n32:64-S128\"";
    accepted("wasm32", &gate.on_path(&["--target=wasm32"], fixture)?, &[WASM32, layout, "define i64 @main"])?;
    accepted("wasm32 triple", &gate.on_path(&["--target=wasm32-unknown-unknown"], fixture)?, &[WASM32])?;
    let host = accepted("host", &gate.on_path(&["--target=host"], fixture)?, &[])?;
    require(host == native, "--target=host differs from the default target")?;
    // native_cross_target_matrix covers what these targets produce.
    for target in [
        "x86_64-unknown-linux-gnu",
        "aarch64-unknown-linux-gnu",
        "i686-unknown-linux-gnu",
        "armv7-unknown-linux-gnueabihf",
    ] {
        let output = gate.on_path(&[&format!("--target={target}")], fixture)?;
        accepted(target, &output, &[&format!("target triple = \"{target}\"")])?;
    }
    for target in ["riscv64-unknown-linux-gnu", "powerpc64le-unknown-linux-gnu"] {
        let output = gate.on_path(&[&format!("--target={target}")], fixture)?;
        refused(target, &output, 2, &["unknown target triple"])?;
    }
    for flags in [
        &["--target=wasm32", "--target=wasm32"][..],
        &["--does-not-exist", "--does-not-exist"],
        &["--cpu=generic"],
        &["--target=host", "--target=wasm32"],
        &["--target=wasm32", "--target=host"],
        &["--target="],
    ] {
        refused(&flags.join(" "), &gate.on_path(flags, fixture)?, 2, &[])?;
    }
    Ok(())
}

/// Language features this backend does not lower yet.
pub fn value_boundaries(compiler: &Path, cases: &Path) -> Result<(), String> {
    let gate = Gate::new(compiler)?;
    gate.accepts("arithmetic", &[], "pub fnc main():int{return (5+3)*7-14;}", &[])?;
    for (name, source) in read_cases(cases)? {
        gate.refuses(&name, &[], &source, 1, &["oreslang-llvmc:"])?;
    }
    Ok(())
}

/// `cpu`, `gpu` and `nb` blocks are refused, not run as ordinary code.
pub fn cpu_gpu_nb(compiler: &Path, cases: &Path) -> Result<(), String> {
    let gate = Gate::new(compiler)?;
    let cases = read_cases(cases)?;
    require(cases.len() == 10, format!("expected 10 cases, found {}", cases.len()))?;
    gate.accepts("control", &[], CONTROL, &[])?;
    for (name, source) in cases {
        let output = gate.on_source(&[], &(source + "\n"))?;
        refused(&name, &output, 1, &[])?;
        require(stderr(&output).starts_with("oreslang-llvmc: "), format!("{name}: {}", stderr(&output)))?;
    }
    Ok(())
}

/// A deployment profile without a backend never falls back to host IR.
pub fn deployment_profiles(compiler: &Path) -> Result<(), String> {
    let gate = Gate::new(compiler)?;
    let missing = gate.temp.path.join("missing.atto");
    for profile in ["ebpf-xdp", "ebpf-tc", "carrier-linux", "fpga-hls", "asic-rtl"] {
        let flag = format!("--deployment-profile={profile}");
        let named = format!("deployment profile '{profile}'");
        for flags in [&[flag.as_str()][..], &["--target=host", &flag], &["--target=wasm32", &flag]] {
            let output = gate.on_path(flags, &missing)?;
            refused(&flags.join(" "), &output, 2, &[&named, "refusing host fallback"])?;
        }
    }
    for flags in [
        &["--deployment-profile=ebpf-XDP"][..],
        &["--deployment-profile="],
        &["--deployment-profile=ebpf-xdp,host"],
        &["--deployment-profile"],
        &["--deployment-profile=ebpf-xdp", "--deployment-profile=asic-rtl"],
    ] {
        refused(&flags.join(" "), &gate.on_path(flags, &missing)?, 2, &[])?;
    }
    Ok(())
}

/// Build profiles are refused rather than weakened.
pub fn build_profiles(compiler: &Path) -> Result<(), String> {
    let gate = Gate::new(compiler)?;
    const SOURCE: &str = "fnc answer(): int { return 42; }\n";
    for flag in ["--release", "--strict-aot", "--hard-rt"] {
        gate.refuses(flag, &[flag], SOURCE, 2, &["rejected rather than weakened"])?;
    }
    gate.refuses("two profiles", &["--release", "--strict-aot"], SOURCE, 2, &["mutually exclusive"])?;
    gate.refuses("freestanding host", &["--freestanding"], SOURCE, 2, &["thumbv7m-none-eabi"])?;
    gate.accepts("cortex-m", &["--freestanding", "--target=thumbv7m-none-eabi"], SOURCE, &["target triple"])?;
    Ok(())
}

/// Which targets take `ores.core` and which take `ores.std`.
pub fn library_profiles(compiler: &Path) -> Result<(), String> {
    let gate = Gate::new(compiler)?;
    const SOURCE: &str = "pub fnc probe(int value): int { return value + 1; }\n";
    const CORE: &str = "--library-profile=core";
    const STD: &str = "--library-profile=std";
    const CORTEX: &str = "--target=thumbv7m-none-eabi";
    const WASM: &str = "--target=wasm32-unknown-unknown";
    for flags in [
        &["--target=host"][..],
        &["--target=host", STD],
        &[CORTEX],
        &[CORTEX, CORE],
        &[WASM, CORE],
    ] {
        gate.accepts(&flags.join(" "), flags, SOURCE, &[])?;
    }
    gate.refuses("core on the host", &["--target=host", CORE], SOURCE, 2, &["freestanding"])?;
    gate.refuses("std on cortex-m", &[CORTEX, STD], SOURCE, 2, &["ores.std"])?;
    gate.refuses("std on wasm32", &[WASM, STD], SOURCE, 2, &["ores.std"])?;
    for name in ["alloc", "actor", "otp", "hosted", "freestanding-core", "CORE", ""] {
        gate.refuses(name, &[&format!("--library-profile={name}")], SOURCE, 2, &["core or std"])?;
    }
    gate.refuses("twice", &[STD, STD], SOURCE, 2, &["duplicate library-profile"])
}

/// Option and Result composition that this backend does not have yet.
pub fn functional_composition(compiler: &Path, fixtures: &Path) -> Result<(), String> {
    let gate = Gate::new(compiler)?;
    let fixture = |name: &str| -> Result<String, String> {
        let path = fixtures.join(name);
        fs::read_to_string(&path).map_err(|e| format!("{}: {e}", path.display()))
    };
    gate.accepts("control", &[], &fixture("forward-call-main.ores")?, &[])?;
    for name in [
        "unsupported-option-composition.ores",
        "unsupported-result-composition.ores",
        "unsupported-question-propagation.ores",
    ] {
        gate.refuses(name, &[], &fixture(name)?, 1, &[])?;
    }
    Ok(())
}

/// The scalar effect report, byte for byte, and programs it cannot describe.
pub fn scalar_effects(compiler: &Path) -> Result<(), String> {
    let gate = Gate::new(compiler)?;
    const FLAG: &str = "--emit-scalar-effect-ir";
    const SOURCE: &str = "fnc answer(): int { return 40 + 2; }\n";
    const UNIT: &str = "{\"kind\":\"compute\",\"units\":1}";
    let wanted = format!(
        "{{\"schema_version\":1,\"functions\":[{{\"name\":\"answer\",\"operations\":[{UNIT},{UNIT},{UNIT}]}}]}}"
    );
    let output = gate.on_source(&[FLAG], SOURCE)?;
    require(
        output.status.success() && stdout(&output) == wanted,
        format!("expected exactly {wanted}, got {output:?}"),
    )?;
    for source in [
        "fnc answer(): int { return read_external(); }\n",
        "fnc answer(): int { return -42; }\n",
        "fnc answer(int x): int { return x + 1; }\n",
        "fnc answer(): int { return 1; }\nfnc answer(): int { return 2; }\n",
    ] {
        gate.refuses(source, &[FLAG], source, 1, &[])?;
    }
    gate.refuses("with --tree-shake", &[FLAG, "--tree-shake"], SOURCE, 2, &[])
}

/// Structural parameters, callables, tuples and match arms.
pub fn structural(compiler: &Path) -> Result<(), String> {
    let gate = Gate::new(compiler)?;
    gate.accepts("control", &[], CONTROL, &[])?;
    for (label, source) in [
        (
            "structural parameter",
            "define interface Shape\n  x: int;\nend\n\
             fnc take(structural Shape value): int { return value.x; }\nfnc main(): int { return 1; }\n",
        ),
        ("structural callable", "structural fnc main(): int { return 1; }\n"),
        (
            "positional tuple shorthand",
            "fnc take((int, int, string?) value): int { return 1; }\nfnc main(): int { return take((5, 3)); }\n",
        ),
        (
            "structural positional tuple",
            "fnc take(structural (int, int, string?) value): int { return 1; }\n\
             fnc main(): int { return take(...(5, 3, \"foo\", \"start\")); }\n",
        ),
        (
            "structural match",
            "fnc main(): int {\n  match 1 over\n    on structural { x: int } value -> { return value.x; }\n    \
             on _ -> { return 1; }\n  end\n}\n",
        ),
    ] {
        gate.refuses(label, &[], source, 1, &[])?;
    }
    Ok(())
}

/// Two members of a trait or interface clash only with the same name and arity.
pub fn member_namespace(compiler: &Path) -> Result<(), String> {
    let gate = Gate::new(compiler)?;
    let program = |kind: &str, braces: bool, members: [String; 2]| {
        let (open, close) = if braces { ("{", "}") } else { ("as", "end") };
        format!("declare {kind} MemberProbe {open}\n{}\n{close}\n\n{CONTROL}", members.join("\n"))
    };
    let slots: Vec<(&str, usize)> = ["read", "write"].into_iter().flat_map(|name| (0..3).map(move |n| (name, n))).collect();
    let method = |(name, arity): (&str, usize), result: &str| {
        let parameters: Vec<String> = (0..arity).map(|i| format!("int p{i}")).collect();
        format!("fnc {name}({}): {result};", parameters.join(", "))
    };
    let (mut distinct, mut clashing, mut fields) = (0, 0, 0);
    for kind in ["trait", "interface"] {
        for braces in [false, true] {
            for &first in &slots {
                for &second in &slots {
                    let source = program(kind, braces, [method(first, "int"), method(second, "bool")]);
                    let label = format!("{kind} braces={braces} {first:?} {second:?}");
                    if first == second {
                        gate.refuses(&label, &[], &source, 1, &["TYPE_ONLY_DUPLICATE_MEMBER"])?;
                        clashing += 1;
                        continue;
                    }
                    let output = gate.on_source(&[], &source)?;
                    let ir = accepted(&label, &output, &[])?;
                    require(
                        ir.starts_with("; ModuleID") && !ir.contains("@MemberProbe") && output.stderr.is_empty(),
                        format!("{label}: a declaration must leave no trace: {}", stderr(&output)),
                    )?;
                    distinct += 1;
                }
            }
            // Fields are refused for now, whether or not a method has their name.
            for field in ["value: int;", "read: int;"] {
                for field_first in [false, true] {
                    let mut members = [field.to_string(), "fnc read(): int;".to_string()];
                    if !field_first {
                        members.reverse();
                    }
                    let label = format!("{kind} braces={braces} {members:?}");
                    gate.refuses(&label, &[], &program(kind, braces, members), 1, &[])?;
                    fields += 1;
                }
            }
        }
    }
    require((distinct, clashing, fields) == (120, 24, 16), format!("ran {distinct}, {clashing} and {fields} cases"))
}

/// Sealed, final and `permits` hierarchies, and plain inheritance.
pub fn sealed_permits(compiler: &Path) -> Result<(), String> {
    let gate = Gate::new(compiler)?;
    const SEALED: &str = "native sealed/final/permits hierarchy unsupported";
    for (label, classes, diagnostic) in [
        (
            "sealed class with permits",
            "define sealed class WebEvent permits Click, Scroll as end\n\
             define final class Click from WebEvent as end\n\
             define final class Scroll extends WebEvent as end\n",
            SEALED,
        ),
        (
            "sealed class without permits",
            "define sealed class WebEvent as end\ndefine final class Click extends WebEvent as end\n",
            SEALED,
        ),
        ("final class", "define final class Click as end\n", SEALED),
        (
            "sealed interface",
            "define sealed interface WebEvent permits Click as end\n\
             define final class Click implements WebEvent as end\n",
            SEALED,
        ),
        (
            "permits without sealed",
            "define class WebEvent permits Click as end\ndefine class Click extends WebEvent as end\n",
            SEALED,
        ),
        (
            "plain inheritance",
            "define class Parent as end\ndefine class Child from Parent as end\n",
            "native class inheritance/virtual slots unsupported",
        ),
    ] {
        gate.refuses(label, &[], &format!("{classes}{CONTROL}"), 1, &[diagnostic])?;
    }
    Ok(())
}

/// Checks the checker: fake compilers that do one thing wrong must not pass.
/// Each runs `first`, and then refuses its program with `message`.
#[cfg(unix)]
fn fake_compilers(first: &str, message: &str, check: impl Fn(&Path) -> Result<(), String>) -> Result<(), String> {
    use std::os::unix::fs::PermissionsExt;
    let temp = TempDir::new("atto-fake-compilers-").map_err(|e| e.to_string())?;
    // One program that reads what to do from a file: macOS delays each new program.
    let (fake, script_file) = (temp.path.join("compiler"), temp.path.join("script"));
    fs::write(&fake, format!("#!/bin/sh\n. '{}'\n", script_file.display())).map_err(|e| e.to_string())?;
    fs::set_permissions(&fake, fs::Permissions::from_mode(0o755)).map_err(|e| e.to_string())?;
    let say = format!("echo '{message}' >&2");
    for (name, script, complaint) in [
        ("correct", format!("{say}; exit 1"), None),
        ("leaves a file", format!("echo ir > leak.ll; {say}; exit 1"), Some("left files behind: [")),
        ("changes the source", format!("echo more >> \"$1\"; {say}; exit 1"), Some("changed its source")),
        ("prints IR", format!("echo 'define i32 @main()'; {say}; exit 1"), Some("define i32 @main()")),
        ("other diagnostic", "echo 'unrelated parser failure' >&2; exit 1".into(), Some("unrelated parser failure")),
        ("no diagnostic", "exit 1".into(), Some("must be refused")),
        ("exits with 0", format!("{say}; exit 0"), Some("must be refused")),
        ("is killed", format!("{say}; kill -9 $$"), Some("must be refused")),
    ] {
        fs::write(&script_file, format!("{first}\n{script}\n")).map_err(|e| e.to_string())?;
        let outcome = check(&fake);
        let right = match (&outcome, complaint) {
            (Ok(()), None) => true,
            (Err(message), Some(text)) => message.contains(text),
            _ => false,
        };
        require(right, format!("a compiler that {name}: {outcome:?}"))?;
    }
    Ok(())
}

#[cfg(unix)]
pub fn sealed_permits_selftest() -> Result<(), String> {
    fake_compilers(
        "",
        "native sealed/final/permits hierarchy unsupported; native class inheritance/virtual slots unsupported",
        sealed_permits,
    )
}

const TUPLE_PARAMETER: &str =
    "native positional tuple parameter requires verified readonly-slot and optional-tail lowering";
const TUPLE_WIDTH: &str = "native structural positional tuple requires verified readonly-width and nonescape lowering";
const TUPLE_RETURN: &str = "native positional tuple return requires verified tuple ABI lowering";

/// Tuples as parameters and results are refused, each with its own diagnostic.
pub fn tuple_types(compiler: &Path, entry: &str) -> Result<(), String> {
    let gate = Gate::new(compiler)?;
    gate.accepts("control", &[], CONTROL, &[GUEST_MAIN])?;
    for (signature, diagnostic) in [
        ("take(tuple (int, int, string?) value): int", TUPLE_PARAMETER),
        ("take((int, int, string?) value): int", TUPLE_PARAMETER),
        ("take(structural (int, int, string?) value): int", TUPLE_WIDTH),
        ("take(): tuple (int, int)", TUPLE_RETURN),
    ] {
        gate.refuses(signature, &[], &format!("fnc {signature} {{ return 1; }}\n{entry}"), 1, &[diagnostic])?;
    }
    Ok(())
}

#[cfg(unix)]
pub fn tuple_types_selftest() -> Result<(), String> {
    // A fake compiler has to get the control right, or nothing else is checked.
    let control = format!("grep -q 'return 42' \"$1\" && {{ echo '{GUEST_MAIN}'; exit 0; }}");
    let messages = format!("{TUPLE_PARAMETER}; {TUPLE_WIDTH}; {TUPLE_RETURN}");
    let check = |fake: &Path| tuple_types(fake, "");
    fake_compilers(&control, &messages, check)?;
    let refuses_all = fake_compilers("", &messages, check);
    require(
        refuses_all.as_ref().is_err_and(|message| message.contains("control: must compile")),
        format!("a compiler that refuses everything: {refuses_all:?}"),
    )
}

/// `Result` and `Option` are not lowered, and cannot be redefined either.
pub fn result_source(compiler: &Path) -> Result<(), String> {
    let gate = Gate::new(compiler)?;
    const TAGGED: &str = "native Result<void, ArrayError> requires tagged construction";
    const BUILTIN: &str = "native builtin Result/Option names cannot be redefined as classes";
    let ir = gate.accepts("control", &[], CONTROL, &[])?;
    require(ir.starts_with("; ModuleID"), "the control is not an LLVM module")?;
    let class = |name: &str| format!("define class {name} as\n  int code: 1\nend\n{CONTROL}");
    for (source, diagnostic) in [
        ("fnc consume(Result<void, ArrayError> value): int { return 0; }", TAGGED),
        ("fnc make(): Result<void, ArrayError> { return Ok(); }", TAGGED),
        ("fnc make(): Result<void, String> { return Ok(); }", "requires nominal ArrayError specialization"),
        (
            "fnc make(): Result<int, ArrayError> { return Ok(0); }",
            "native generic Result<T,E> requires source tagged-value lowering",
        ),
        ("fnc make(): int { val outcome: Result<void, ArrayError> = Ok(); return 0; }", TAGGED),
        ("fnc make(): int { let Result<void, ArrayError> outcome = Ok(); return 0; }", TAGGED),
        (&class("Result"), BUILTIN),
        (&class("Option"), BUILTIN),
    ] {
        gate.refuses(source, &[], source, 1, &[diagnostic])?;
    }
    Ok(())
}

/// Tuples in a value pipe, valid and invalid alike: there is no tuple ABI yet.
/// The five programs are the ones of conformance PR 677.
pub fn tuple_pipe(compiler: &Path) -> Result<(), String> {
    let gate = Gate::new(compiler)?;
    gate.accepts("control", &[], CONTROL, &[GUEST_MAIN])?;
    for (label, source) in [
        (
            "valid program",
            "fnc fetch(): Tuple[int, int, int] { return tuple(4, 2, 3); }\n\
             fnc validate(Tuple[int, int, int] value): Tuple[int, int, int] { return value; }\n\
             fnc filter(int users, int count): Tuple[int, int, int] { return tuple(users + count, 10, 20); }\n\
             fnc sort(Tuple[int, int, int] value): Tuple[int, int, int] { return value; }\n\
             fnc take(int n, int k): Tuple[int, int] { return tuple(n, k); }\n\
             fnc build(): Tuple[int, int] {\n  return fetch()\n    |> validate\n    \
             |> |users, x, y| -> filter(users, x + y)\n    |> sort\n    \
             |> |sorted, a, b| -> take(sorted, a + b);\n}\n\
             pub fnc main(): void {\n  stdio.println(build() |> |one, two| -> one + two);\n  return;\n}\n",
        ),
        (
            "named function does not unpack",
            "fnc add(int a, int b): int { return a + b; }\n\
             pub fnc main(): void { stdio.println(tuple(1, 2) |> add); return; }\n",
        ),
        ("number is no tuple", "pub fnc main(): void { stdio.println(2 |> |a, b| -> a + b); return; }\n"),
        (
            "wrong element type",
            "fnc broken(): Tuple[int, string] { return tuple(1, 2); }\n\
             pub fnc main(): void { broken(); return; }\n",
        ),
        ("wrong size", "pub fnc main(): void { stdio.println(tuple(1, 2) |> |a, b, c| -> a); return; }\n"),
    ] {
        let output = gate.on_source(&[], source)?;
        refused(label, &output, 1, &[])?;
        let message = stderr(&output).to_lowercase();
        for setup in ["no such file", "cannot open file", "unsupported file extension", "cannot read source", "usage:"] {
            require(!message.contains(setup), format!("{label}: refused for another reason: {message}"))?;
        }
    }
    Ok(())
}

/// `otp/…` and `std/otp/…` imports, known, unknown and with `..` in them.
pub fn otp_imports(compiler: &Path, fixture: &Path) -> Result<(), String> {
    let gate = Gate::new(compiler)?;
    let control = gate.on_path(&[], fixture)?;
    let ir = accepted("control", &control, &[])?;
    require(ir.starts_with("; ModuleID") && control.stderr.is_empty(), "the control is not a clean LLVM module")?;
    let modules = ["gen_server", "supervisor", "gen_statem", "application", "event_manager", "registry"];
    for (prefix, diagnostic, others) in [
        ("otp/", "native imports require relative ./ or ../", ["release", "gen_server/../registry"]),
        ("std/otp/", "unknown compiler-owned atto.std module 'std/otp/", ["ets", "a/../../core"]),
    ] {
        for module in modules.iter().chain(&others) {
            let source = format!("import module OtpCase from \"{prefix}{module}\";\n{CONTROL}");
            gate.refuses(&format!("{prefix}{module}"), &[], &source, 1, &[diagnostic])?;
        }
    }
    Ok(())
}

/// Comments inside a template nest 128 deep, and line comments end at any newline.
pub fn template_comments(compiler: &Path) -> Result<(), String> {
    let gate = Gate::new(compiler)?;
    let template = |text: &str| format!("pub fnc main(): int {{\n  const quote = `{text}`;\n  return 42;\n}}\n");
    let nested = |depth: usize| {
        template(&format!("prefix ${{{} nested comment {}\"ok\"}}", "/*".repeat(depth), "*/".repeat(depth)))
    };
    gate.accepts("control", &[], CONTROL, &[GUEST_MAIN])?;
    for depth in [1, 128] {
        gate.accepts(&format!("depth {depth}"), &[], &nested(depth), &[GUEST_MAIN])?;
    }
    for newline in ["\n", "\r", "\r\n"] {
        let source = template(&format!("prefix ${{// ignored }}{newline}\"ok\"}} suffix"));
        gate.accepts(&format!("newline {newline:?}"), &[], &source, &[GUEST_MAIN])?;
    }
    gate.refuses("depth 129", &[], &nested(129), 1, &["block comment nesting limit exceeded (128)"])
}

#[cfg(test)]
mod tests {
    use super::string_object;

    #[test]
    fn reads_an_object_of_strings() {
        let pairs = string_object("{ \"a\": \"x\\n\\\"y\\\"\",\n \"b\" : \"{,}\" }\n").unwrap();
        assert_eq!(pairs, [("a".into(), "x\n\"y\"".into()), ("b".into(), "{,}".into())]);
    }

    #[test]
    fn refuses_anything_else() {
        for text in ["", "{}", "{\"a\":1}", "{\"a\":\"b\"", "{\"a\":\"b\"} x", "{\"a\":\"b\",\"a\":\"c\"}", "{\"a\":\"\\u0041\"}"] {
            assert!(string_object(text).is_err(), "{text}");
        }
    }
}

/// A plain program compiles, and every program of the table is refused.
fn refuses_table(compiler: &Path, table: &[Refused], entry: &str) -> Result<(), String> {
    let gate = Gate::new(compiler)?;
    gate.accepts("control", &[], CONTROL, &[GUEST_MAIN])?;
    for (name, source, diagnostic) in table {
        gate.refuses(name, &[], &with_entry(source, entry), 1, &[diagnostic])?;
    }
    Ok(())
}

/// Ownership errors, and async, channel and select forms that are not lowered.
pub fn ownership(compiler: &Path) -> Result<(), String> {
    refuses_table(compiler, cases::OWNERSHIP, "")
}

pub fn abstract_methods(compiler: &Path) -> Result<(), String> {
    refuses_table(compiler, cases::ABSTRACT, cases::RETURNS_0)
}

pub fn class_fields(compiler: &Path) -> Result<(), String> {
    refuses_table(compiler, cases::BAD_FIELDS, cases::RETURNS_0)?;
    let gate = Gate::new(compiler)?;
    for (name, source) in cases::FIELDS {
        gate.accepts(name, &[], source, &[])?;
    }
    Ok(())
}

/// Composing `Option`, `Result`, `Future` and `Observable` is not lowered.
pub fn composition(compiler: &Path) -> Result<(), String> {
    let gate = Gate::new(compiler)?;
    gate.accepts("control", &[], CONTROL, &[GUEST_MAIN])?;
    for (name, source) in cases::COMPOSITION {
        gate.refuses(name, &[], source, 1, &["oreslang-llvmc:"])?;
    }
    Ok(())
}

/// A result type follows `:` or `->`, and nothing else.
pub fn return_arrows(compiler: &Path) -> Result<(), String> {
    let gate = Gate::new(compiler)?;
    for source in [
        "pub fnc main(): int { return 42; }",
        "pub fnc main() -> int { return 42; }",
        "pub fnc main(): void { return; }",
        "pub fnc main() -> void { return; }",
        "pub fnc main() -> int { return add(40, 2); }\nfnc add(int a, int b) -> int { return a + b; }",
    ] {
        gate.accepts(source, &[], source, &[])?;
    }
    for (source, diagnostic) in [
        ("pub fnc main() - > int { return 42; }", "expected '->'"),
        ("pub fnc main() => int { return 42; }", "expected '->'"),
        ("pub fnc main() -> Unknown { return 42; }", "OS entrypoint requires int or void"),
        (
            "define class Counter as val int count -> 1; end",
            "final class field requires declaration-site initializer",
        ),
    ] {
        gate.refuses(source, &[], source, 1, &[diagnostic])?;
    }
    Ok(())
}

/// `critical` and `suspends` before a function are refused, and ignored in a comment.
pub fn critical_suspends(compiler: &Path) -> Result<(), String> {
    let gate = Gate::new(compiler)?;
    gate.accepts("in a comment", &[], "pub fnc main(): int { return 42; } // critical suspends\n", &[GUEST_MAIN])?;
    for (words, diagnostic) in [
        ("critical suspends", "E_CRITICAL_SUSPENDS_DECL"),
        ("suspends critical", "E_CRITICAL_SUSPENDS_DECL"),
        ("pub critical suspends", "E_CRITICAL_SUSPENDS_DECL"),
        ("critical", "E_CRITICAL_UNLOWERED"),
        ("pub critical", "E_CRITICAL_UNLOWERED"),
        ("suspends", "native suspends declaration requires suspension-aware borrow checking"),
    ] {
        gate.refuses(words, &[], &format!("{words} fnc main(): int {{ return 42; }}\n"), 1, &[diagnostic])?;
    }
    Ok(())
}

/// Types with `min` and `max` can be described, but not used for values yet.
pub fn refinements(compiler: &Path) -> Result<(), String> {
    let gate = Gate::new(compiler)?;
    gate.accepts("control", &[], CONTROL, &[GUEST_MAIN])?;
    const CODE: &str = "declare type Code = int with min 0 and max 5;\n";
    let described = gate.on_source(&["--constraint-descriptors"], CODE)?;
    let line = stdout(&described);
    let fields: Vec<_> = line.trim().split('\t').collect();
    require(
        described.status.success()
            && described.stderr.is_empty()
            && fields.len() == 7
            && fields.starts_with(&["descriptor", "ores.type-constraint.v1", "Code", "i64", "true"]),
        format!("the description of a type: {described:?}"),
    )?;
    for (source, diagnostic) in [
        (&*format!("{CODE}fnc read(Code code): int {{ return code; }}\n"), "CONSTRAINT_VALIDATION_BRIDGE_REQUIRED"),
        ("@Range(min=0,max=5)\ndeclare type Percentage = int;\n", "expected "),
        ("declare type NonEmpty = string with min 1;\n", "CONSTRAINT_REPRESENTATION_UNSUPPORTED"),
        ("declare type NonBlank = string where it.length > 0;\n", "expected ';'"),
        ("define newtype Username(string);\n", "expected 'module', 'class'"),
        ("declare type Code = int with value gte 0;\n", "CONSTRAINT_PREDICATE_UNSUPPORTED"),
        ("declare type Proof = Valid<int, UserSchema>;\n", "expected ';'"),
    ] {
        gate.refuses(source, &[], source, 1, &[diagnostic])?;
    }
    Ok(())
}

/// The parser stops at the first suspending function of the shared callback
/// example. Registering a callback is not lowered either.
pub fn callback_context(compiler: &Path, fixture: &Path) -> Result<(), String> {
    let gate = Gate::new(compiler)?;
    gate.accepts("control", &[], CONTROL, &[GUEST_MAIN])?;
    let source = fs::read_to_string(fixture).map_err(|e| format!("{}: {e}", fixture.display()))?;
    gate.refuses("the callback example", &[], &source, 1, &["native suspends declaration requires suspension-aware"])
}
