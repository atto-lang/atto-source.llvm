//! Lowers tenant source or Wasm to a loadable guest library for an in-process tenant VM.
//!
//! `.atto -> LLVM IR -> wasm32 -> ADMIT -> wasm2c -> clang -> guest library + manifest`
//!
//! With `--typed-compiler`, `atto-nominal-wasm` of atto-source.rs compiles `.atto` straight to Wasm instead. Its actors take
//! typed messages, and `actors.json` beside the manifest says which. A `.wasm` file from that compiler works the same way.
//!
//! This tool, not the host, is the security boundary: it is what makes the addressing rule true of tenant code. It fails
//! closed. Anything it cannot positively recognize is refused, and tenant input cannot reach a tool without a time and
//! memory limit, because it would otherwise be able to stall the service or exhaust memory while being compiled.
//!
//! Run it on a machine or under a sandbox you are willing to lose: clang and wasm2c parse data the tenant chose. Its output
//! is pinned by digest, and only that digest should be loaded.
use atto_lower_guest::admit::{admit, Report, HOST_IMPORTS, MAX_MODULE_BYTES, PAGE};
use atto_lower_guest::interface::Interface;
use atto_lower_guest::library::{imports, library_name, link, list, quoted, replace, Rules, Work, MACOS};
use atto_lower_guest::tools::Limits;
use atto_lower_guest::{refuse, sha256, Refused};
use std::collections::BTreeSet;
use std::fs;
use std::path::{Path, PathBuf};

// Part of this tool, so that a guest can not be built with an adapter or clamps of another version.
const ADAPTER: &str = include_str!("../../guest_adapter.c");
const CLAMPS: &str = include_str!("../../guest_speculation.h");
const CLAMP: &str = include_str!("../../guest_clamp.h");
const GUEST_ABI: &str = include_str!("../../../../src/main/cpp/oreslang/runtime/TenantVmGuestAbi.h");

const MAX_MEMORY_BYTES: u64 = 256 << 20;
const MAX_FRAME_BYTES: u64 = 512 << 10; // half of the carrier's guard, so one frame can never step over it

const ALLOWED_WRITABLE_SYMBOL: &str = "g_host";

/// Language features of wabt's tools. Each release turns more on by default, and some of them would break the addressing
/// rule. So everything a given tool can disable is disabled, except for the first four, including what it adds later.
const ALLOWED_FEATURES: [&str; 4] = ["mutable-globals", "saturating-float-to-int", "sign-extension", "multi-value"];
/// wasm2c's other `--disable-` options are not language features.
const OTHER_FEATURES: &str =
    "exceptions simd threads function-references tail-call bulk-memory reference-types annotations
    code-metadata gc memory64 multi-memory extended-const relaxed-simd custom-page-sizes compact-imports wide-arithmetic
    stack-switching custom-descriptors";

const ACTOR_EXPORTS: [&str; 5] = ["init", "on_message", "fields", "field_get", "field_set"];

struct Options {
    input: PathBuf,
    out: PathBuf,
    /// Bounds checks keep actors of one tenant apart and give Wasm its specified traps. The cage still has to hold if they
    /// fail. `guard` runs the same code with no checks, so that tests can show the cage alone protects other tenants.
    guard: bool,
    memory_bytes: u64,
    scratch_bytes: u64,
    state_bytes: u64,
    wasm_rt_include: String,
    compiler: String,
    typed_compiler: Option<String>,
    clang: String,
    wasm_clang: String,
    wasm_ld: String,
    wat2wasm: String,
    wasm2c: String,
    nm: String,
    objdump: String,
    test_defines: Vec<String>,
    limits: Limits,
}

const USAGE: &str = "usage: atto-lower-guest INPUT --out FOLDER [options]

INPUT is .atto, .ll, .wat or .wasm
  --compiler FILE           oreslang-llvmc, for .atto with actors that take one int
  --typed-compiler FILE     atto-nominal-wasm, for .atto with actors that take typed messages
  --state-bytes N           what such an actor can keep between messages (16384)
  --clang FILE              lowers generated C for this host
  --wasm-clang FILE         lowers IR to wasm32, when --clang cannot
  --wasm-ld, --wat2wasm, --wasm2c, --nm, --objdump FILE
  --wasm-rt-include FOLDER  holds wasm-rt.h of the same wabt release as wasm2c (../include from wasm2c)
  --memory-bytes N          of each actor (131072)
  --scratch-bytes N         (4096)
  --tool-seconds N          CPU time for each tool (120)
  --tool-memory-bytes N     address space for each tool, on Linux (4 GiB)
  --mode bounds|guard       guard is for tests of the cage alone, not for production
  --test-define NAME=VALUE  fault injection, for tests only";

impl Options {
    fn read(arguments: impl Iterator<Item = String>) -> Result<Self, String> {
        let mut input = None;
        let mut out = None;
        let mut wasm_rt_include = None;
        let mut options = Self {
            input: PathBuf::new(),
            out: PathBuf::new(),
            guard: false,
            memory_bytes: 2 * PAGE,
            scratch_bytes: 4096,
            state_bytes: 16384,
            wasm_rt_include: String::new(),
            compiler: "oreslang-llvmc".into(),
            typed_compiler: None,
            clang: "clang".into(),
            wasm_clang: String::new(),
            wasm_ld: "wasm-ld".into(),
            wat2wasm: "wat2wasm".into(),
            wasm2c: "wasm2c".into(),
            nm: "nm".into(),
            objdump: "objdump".into(),
            test_defines: Vec::new(),
            limits: Limits { seconds: 120, memory_bytes: 4 << 30 },
        };
        let mut arguments = arguments;
        while let Some(name) = arguments.next() {
            if !name.starts_with("--") {
                if input.replace(PathBuf::from(&name)).is_some() {
                    return Err("more than one input".into());
                }
                continue;
            }
            let value = arguments.next().ok_or_else(|| format!("{name} needs a value"))?;
            let number = || {
                value.parse::<u64>().ok().filter(|n| *n > 0).ok_or_else(|| format!("bad number for {name}: {value}"))
            };
            match name.as_str() {
                "--out" => out = Some(PathBuf::from(value)),
                "--wasm-rt-include" => wasm_rt_include = Some(value),
                "--compiler" => options.compiler = value,
                "--typed-compiler" => options.typed_compiler = Some(value),
                "--state-bytes" => options.state_bytes = number()?,
                "--clang" => options.clang = value,
                "--wasm-clang" => options.wasm_clang = value,
                "--wasm-ld" => options.wasm_ld = value,
                "--wat2wasm" => options.wat2wasm = value,
                "--wasm2c" => options.wasm2c = value,
                "--nm" => options.nm = value,
                "--objdump" => options.objdump = value,
                "--memory-bytes" => options.memory_bytes = number()?,
                "--scratch-bytes" => options.scratch_bytes = number()?,
                "--tool-seconds" => options.limits.seconds = number()?.min(86400),
                "--tool-memory-bytes" => options.limits.memory_bytes = number()?,
                "--test-define" => options.test_defines.push(value),
                "--mode" if value == "bounds" => options.guard = false,
                "--mode" if value == "guard" => options.guard = true,
                _ => return Err(format!("bad option: {name} {value}")),
            }
        }
        options.input = input.ok_or("no input")?;
        options.out = out.ok_or("no --out")?;
        options.wasm_rt_include = match wasm_rt_include {
            Some(folder) => folder,
            None => include_beside(&options.wasm2c).ok_or("no wasm-rt.h beside wasm2c: give --wasm-rt-include")?,
        };
        if options.wasm_clang.is_empty() {
            options.wasm_clang.clone_from(&options.clang);
        }
        Ok(options)
    }
}

/// The folder with wabt's header, from where its `wasm2c` is installed. `tool` is a path, or a name to look up in PATH.
fn include_beside(tool: &str) -> Option<String> {
    let file = if tool.contains('/') {
        PathBuf::from(tool)
    } else {
        std::env::split_paths(&std::env::var_os("PATH")?).map(|folder| folder.join(tool)).find(|file| file.is_file())?
    };
    let include = file.parent()?.parent()?.join("include");
    include.join("wasm-rt.h").is_file().then(|| include.to_str().map(String::from))?
}

fn locked_features(options: &Options, tool: &str) -> Result<Vec<String>, Refused> {
    let help = options.limits.text(&format!("features of {tool}"), tool, &["--help"])?;
    let found: BTreeSet<&str> = help
        .split("--disable-")
        .skip(1)
        .map(|rest| {
            rest.split(|c: char| !(c.is_ascii_lowercase() || c.is_ascii_digit() || c == '-')).next().unwrap_or("")
        })
        .collect();
    Ok(found
        .into_iter()
        .filter(|name| {
            OTHER_FEATURES.split_whitespace().any(|feature| feature == *name) && !ALLOWED_FEATURES.contains(name)
        })
        .map(|name| format!("--disable-{name}"))
        .collect())
}

/// How many actor types there are, in the order the compiler numbered them, and whether there is a main.
#[derive(Clone, Copy)]
struct Kinds {
    actors: usize,
    main: bool,
}

fn source_kinds(ir: &str) -> Result<Kinds, Refused> {
    let mut indexes: Vec<usize> = ir
        .split("define i64 @oreslang_vm_actor_")
        .skip(1)
        .filter_map(|rest| rest.split_once("_on_message(")?.0.parse().ok())
        .collect();
    indexes.sort_unstable();
    if indexes.is_empty() || indexes.iter().enumerate().any(|(want, index)| want != *index) {
        return refuse("no tenant VM actors in this IR; was it compiled with --guest-abi=tenant-vm?");
    }
    Ok(Kinds { actors: indexes.len(), main: ir.contains("define i64 @main()") })
}

fn required_exports(kinds: Kinds) -> Vec<String> {
    let actor = |i| ACTOR_EXPORTS.iter().map(move |name| format!("oreslang_vm_actor_{i}_{name}"));
    (0..kinds.actors).flat_map(actor).chain(kinds.main.then(|| "main".into())).collect()
}

/// One turn function for each actor and for main, and what a restart needs.
fn typed_exports(kinds: Kinds) -> Vec<String> {
    let turns = (0..kinds.actors).map(|i| format!("atto_turn_{i}"));
    let main = kinds.main.then(|| "atto_turn_main".into());
    let state = ["atto_state_at", "atto_state_length", "atto_restore"].map(String::from);
    turns.chain(main).chain(state).collect()
}

/// Returns the module, and for source also its kinds.
fn to_wasm(options: &Options, work: &Work, source: &[u8]) -> Result<(Vec<u8>, Option<Kinds>), Refused> {
    let wasm = work.file("guest.wasm");
    let input = options.input.to_str().map_or_else(|| refuse("the input's path is not UTF-8"), Ok)?;
    let limits = &options.limits;
    let kinds = match options.input.extension().and_then(|extension| extension.to_str()) {
        Some("wasm") => {
            fs::write(&wasm, source)?;
            None
        }
        Some("wat") => {
            let mut arguments = locked_features(options, &options.wat2wasm)?;
            arguments.extend([input.into(), "-o".into(), wasm.clone()]);
            limits.run("wat2wasm", &options.wat2wasm, &arguments)?;
            None
        }
        Some("atto") if options.typed_compiler.is_some() => {
            let compiler = options.typed_compiler.as_deref().unwrap_or_default();
            let state = options.state_bytes.to_string();
            // That compiler refuses a path with "..".
            let (folder, name) = (options.input.parent(), options.input.file_name().unwrap_or_default());
            let folder = folder.filter(|folder| !folder.as_os_str().is_empty()).unwrap_or(Path::new("."));
            let input = fs::canonicalize(folder)?.join(name);
            limits.run(
                "compile",
                compiler,
                &["--tenant-vm", "--state-bytes", &state, &input.to_string_lossy(), "-o", &wasm],
            )?;
            None
        }
        Some(extension @ ("atto" | "ores" | "ll")) => {
            let ir = if extension == "ll" {
                source.to_vec()
            } else {
                limits.run("compile", &options.compiler, &["--target=wasm32", "--guest-abi=tenant-vm", input])?
            };
            let kinds = source_kinds(&String::from_utf8_lossy(&ir))?;
            let (ir_file, object, allowed) =
                (work.file("guest.ll"), work.file("guest.o"), work.file("host-imports.txt"));
            fs::write(&ir_file, ir)?;
            fs::write(&allowed, HOST_IMPORTS.map(|import| format!("{}\n", import.0)).concat())?;
            let to_object = ["--target=wasm32-unknown-unknown", "-Oz", "-nostdlib", "-x", "ir", "-mno-bulk-memory"];
            let rest = ["-mno-reference-types", "-mno-simd128", "-c", &ir_file, "-o", &object];
            limits.run("IR to wasm32", &options.wasm_clang, &[&to_object[..], &rest].concat())?;
            let memory = options.memory_bytes;
            let mut link = vec!["--no-entry".into(), "--import-memory".into(), "--gc-sections".into()];
            link.extend([format!("--initial-memory={memory}"), format!("--max-memory={memory}"), "-z".into()]);
            link.extend([
                format!("stack-size={}", memory / 2),
                "--stack-first".into(),
                format!("--allow-undefined-file={allowed}"),
            ]);
            link.extend(required_exports(kinds).iter().map(|name| format!("--export={name}")));
            link.extend([object.clone(), "-o".into(), wasm.clone()]);
            limits.run("wasm-ld", &options.wasm_ld, &link)?;
            Some(kinds)
        }
        _ => return refuse(format!("unknown input type: {input}")),
    };
    Ok((fs::read(&wasm)?, kinds))
}

/// Puts the clamps after wasm2c's access macros and before their first use. A wasm2c whose output does not have that one
/// place is refused: the clamps would silently not apply.
fn harden_speculation(generated: &str) -> Result<String, Refused> {
    const FIRST_USE: &str = "\nDEFINE_LOAD(i32_load, ";
    // How each wasm2c forms an address, newest first. The clamps replace exactly these.
    const FORMS: [(&str, &str); 2] =
        [("(&result, MEM_ADDR", "(MEM_ADDR"), ("(&result, &mem->data[addr],", "(&mem->data[addr], &wrapped,")];
    let parts: Vec<&str> = generated.split(FIRST_USE).collect();
    let before = parts[0].split_whitespace().collect::<Vec<_>>().join(" ");
    let uses = |form: &str| before.contains(&format!("wasm_rt_memcpy{form}"));
    let known = FORMS.iter().any(|(load, store)| uses(load) && uses(store))
        && ["RANGE_CHECK", "CALL_INDIRECT"].iter().all(|name| before.contains(&format!("#define {name}(")));
    match parts[..] {
        [before, after] if known => Ok(format!("{before}\n{CLAMPS}{FIRST_USE}{after}")),
        _ => refuse("this wasm2c's output has no known place for the speculative clamps"),
    }
}

/// The C name of an export, which must be declared in the generated header.
fn generated_name(header: &str, export: &str) -> Result<String, Refused> {
    let name = format!("w2c_guest_{export}");
    let declared = header
        .match_indices(&format!("{name}("))
        .any(|(at, _)| !header[..at].ends_with(|c: char| c.is_alphanumeric() || c == '_'));
    if declared {
        Ok(name)
    } else {
        refuse(format!("generated header does not declare the {export} export"))
    }
}

/// The adapter's own functions. Not the names that it only uses, such as those of the tenant's functions, and not those that
/// the compiler makes up for code it found in several places, because the tenant's code can have the same.
fn adapter_code(listing: &str) -> String {
    let own = |line: &&str| {
        let mut words = line.split_whitespace().rev();
        let (name, kind) = (words.next().unwrap_or(""), words.next().unwrap_or("U"));
        !["U", "w", "v"].contains(&kind) && !name.contains("OUTLINED") && !name.contains("w2c_guest_")
    };
    listing.lines().filter(own).map(|line| format!("{line}\n")).collect()
}

/// The build must contain exactly what the adapter says it does: no surprises from wasm2c.
fn check_library(options: &Options, objects: &[String], library: &str) -> Result<(), Refused> {
    let adapter = options.limits.text("nm", &options.nm, &[&objects[1]])?;
    let adapter = adapter_code(&adapter);
    Rules {
        limits: &options.limits,
        nm: &options.nm,
        objdump: &options.objdump,
        writable: Some(ALLOWED_WRITABLE_SYMBOL),
        trusted: imports(&adapter).into_iter().collect(),
        // A test build without clamps has none to find. With 2 instead of 1 it is refused, which a test wants to see.
        clamped: !options.guard && !options.test_defines.iter().any(|define| define == "ORES_VM_TEST_NO_CLAMP=1"),
    }
    .check(objects, library)
}

fn compile(options: &Options, work: &Work, report: &Report, actors: &[String]) -> Result<String, Refused> {
    let file = |name: &str| work.file(name);
    fs::create_dir_all(file("oreslang/runtime"))?;
    fs::write(file("oreslang/runtime/TenantVmGuestAbi.h"), GUEST_ABI)?;
    fs::write(file("guest_adapter.c"), ADAPTER)?;
    fs::write(file("guest_clamp.h"), CLAMP)?;
    let checks = if options.guard {
        "-DWASM_RT_MEMCHECK_GUARD_PAGES=1 -DWASM_RT_SKIP_SIGNAL_RECOVERY=1"
    } else {
        "-DWASM_RT_MEMCHECK_BOUNDS_CHECK=1"
    };
    // NDEBUG: an assert in generated code would abort the process, with every tenant in it.
    // No jump tables: br_table must not become a table load behind a branch. A mispredicted index would read past the
    // table and jump to what it found.
    // No call-depth counter. It lives in a thread-local on a carrier shared by every tenant, and a kill skips the
    // decrement, so one tenant could use up the depth of the next. The carrier's guard region is the limit instead. The
    // macro changed its name between wabt releases, and a build that misses both fails at link time.
    let fixed = "-std=c11 -O2 -DNDEBUG -fPIC -w -fvisibility=hidden -fwrapv -fno-strict-aliasing
        -fno-delete-null-pointer-checks -fno-finite-loops -fno-stack-protector -fno-sanitize=all -fno-builtin-malloc
        -fno-jump-tables -Werror=frame-larger-than -DWASM_RT_USE_MMAP=1 -DWASM_RT_USE_STACK_DEPTH_COUNT=0
        -DWASM_RT_NONCONFORMING_UNCHECKED_STACK_EXHAUSTION=1";
    let mut flags: Vec<String> = fixed.split_whitespace().chain(checks.split_whitespace()).map(String::from).collect();
    flags.extend([
        format!("-Wframe-larger-than={MAX_FRAME_BYTES}"),
        format!("-DORES_VM_MEMORY_BYTES={}u", options.memory_bytes),
        format!("-DORES_VM_SCRATCH_BYTES={}u", options.scratch_bytes),
        format!("-DORES_VM_TABLE_SLOTS={}", report.table_slots),
        format!("-I{}", work.0.display()),
        format!("-I{}", options.wasm_rt_include),
    ]);
    if !MACOS {
        flags.push("-fstack-clash-protection".into()); // Apple's linker and ABI probe large frames already
    }
    flags.extend(actors.iter().cloned());
    flags.extend(options.test_defines.iter().map(|define| format!("-D{define}")));
    let mut objects = Vec::new();
    for (name, from) in [("guest", "guest.c"), ("adapter", "guest_adapter.c")] {
        let object = file(&format!("{name}.o"));
        let mut arguments = flags.clone();
        arguments.extend(["-c".into(), file(from), "-o".into(), object.clone()]);
        if name == "adapter" {
            // Code that is moved out of it would look like the tenant's, which must not call the host by itself.
            arguments.extend(["-mllvm", "-enable-machine-outliner=never"].map(String::from));
        }
        options.limits.run(&format!("lower {name}"), &options.clang, &arguments)?;
        objects.push(object);
    }
    let library = file(library_name());
    link(&options.limits, &options.clang, &objects, &library)?;
    check_library(options, &objects, &library)?;
    Ok(library)
}

fn lower(options: &Options) -> Result<String, Refused> {
    let size = fs::metadata(&options.input)?.len();
    if size > 4 * MAX_MODULE_BYTES as u64 {
        return refuse(format!("input of {size} bytes is too large"));
    }
    if !options.memory_bytes.is_multiple_of(PAGE) || options.memory_bytes > MAX_MEMORY_BYTES {
        return refuse("memory must be a whole number of Wasm pages, within the limit");
    }
    let source = fs::read(&options.input)?;
    let work = Work::new()?;
    let (module, source_kinds) = to_wasm(options, &work, &source)?;
    let report = admit(&module, options.memory_bytes)?;
    let interface = match (&report.actors, source_kinds) {
        (Some(_), Some(_)) => return refuse("the IR brought a section about typed actors"),
        (Some(text), None) => Some(Interface::read(text)?),
        (None, _) => None,
    };
    if interface.as_ref().is_some_and(|typed| u64::from(typed.state_bytes) > options.memory_bytes) {
        return refuse("an actor keeps more than its memory holds");
    }
    let typed = interface.as_ref().map(|typed| Kinds { actors: typed.actors(), main: typed.has_main() });
    if options.typed_compiler.is_some() && typed.is_none() {
        return refuse("the typed compiler's module does not say which actors it has");
    }
    report.require(&match (source_kinds, typed) {
        (Some(kinds), _) => required_exports(kinds),
        (_, Some(kinds)) => typed_exports(kinds),
        _ => vec!["turn".into()],
    })?;
    // An actor that keeps nothing can have the code without any field.
    let migrates = |kind: usize| report.exports.contains(&format!("atto_migrate_{kind}"));
    if let Some(interface) = &interface {
        let promised = (0..interface.actors()).filter(|kind| interface.says_how_to_migrate(*kind));
        report.require(&promised.map(|kind| format!("atto_migrate_{kind}")).collect::<Vec<_>>())?;
    }
    let kinds = source_kinds.or(typed);

    // Validation happens here too, with every feature that `admit` does not expect turned off.
    let (wasm, generated) = (work.file("guest.wasm"), work.file("guest.c"));
    let mut arguments = locked_features(options, &options.wasm2c)?;
    arguments.extend([wasm, "-o".into(), generated.clone(), "--module-name=guest".into()]);
    options.limits.run("wasm2c", &options.wasm2c, &arguments)?;
    if !options.guard {
        // `guard` tests the cage with nothing in front of it
        fs::write(&generated, harden_speculation(&fs::read_to_string(&generated)?)?)?;
    }
    if let Some(kinds) = kinds {
        let header = fs::read_to_string(work.file("guest.h"))?;
        let mut lines = String::new();
        for i in 0..kinds.actors {
            let exports = if typed.is_some() && migrates(i) {
                vec![format!("atto_turn_{i}"), format!("atto_migrate_{i}")]
            } else if typed.is_some() {
                vec![format!("atto_turn_{i}")]
            } else {
                ACTOR_EXPORTS.iter().map(|name| format!("oreslang_vm_actor_{i}_{name}")).collect()
            };
            let names: Result<Vec<String>, Refused> =
                exports.iter().map(|name| generated_name(&header, name)).collect();
            let mut names = names?;
            if typed.is_some() && !migrates(i) {
                names.push("no_migration".into());
            }
            lines += &format!("ORES_VM_ACTOR({i}, {})\n", names.join(", "));
        }
        if kinds.main {
            let name = if typed.is_some() { "atto_turn_main" } else { "main" };
            lines += &format!("ORES_VM_MAIN({}, {})\n", kinds.actors, generated_name(&header, name)?);
        }
        fs::write(work.file("kinds.inc"), lines)?;
    }
    let mut defines = match &interface {
        Some(typed) => vec!["-DORES_VM_TYPED_ACTORS=1".into(), format!("-DORES_VM_STATE_BYTES={}u", typed.state_bytes)],
        None if kinds.is_some() => vec!["-DORES_VM_SOURCE_ACTOR=1".into()],
        None => vec![],
    };
    if let Some(contract) = interface.as_ref().and_then(|typed| typed.contract(migrates)) {
        fs::write(work.file("contract.inc"), contract)?;
        defines.push("-DATTO_VM_HAS_CONTRACT=1".into());
    }
    if interface.is_some() && report.exports.contains("atto_waiting") {
        defines.push("-DORES_VM_WAITS=1".into());
    }
    let library = fs::read(compile(options, &work, &report, &defines)?)?;
    let digest = sha256::hex(&library);
    let version = |name: &str, tool: &str| -> Result<String, Refused> {
        let text = String::from_utf8_lossy(&options.limits.run(name, tool, &["--version"])?).into_owned();
        Ok(text.lines().next().unwrap_or("").to_string())
    };
    let input = options.input.file_name().map(|name| name.to_string_lossy().into_owned()).unwrap_or_default();
    // contracts/tenant-vm-guest-v1 defines the manifest, and a new field needs a new version of it.
    let (mode, name) = (if options.guard { "guard" } else { "bounds" }, library_name());
    let actors = kinds.map_or(0, |kinds| kinds.actors);
    let main = kinds.filter(|kinds| kinds.main).map_or("null".into(), |kinds| kinds.actors.to_string());
    // Anything in test_defines makes this a test build, not for tenants. Kinds are actor types in source order, then main.
    let manifest = format!(
        r#"{{
  "schema": "ores-tenant-vm-guest-v1",
  "library": "{name}",
  "sha256": "{digest}",
  "input": {},
  "input_sha256": "{}",
  "wasm_sha256": "{}",
  "mode": "{mode}",
  "test_defines": {},
  "memory_bytes": {},
  "scratch_bytes": {},
  "admission": {{"table_slots": {}, "functions": {}, "exports": {}}},
  "kinds": {{"actors": {actors}, "main": {main}}},
  "tools": {{"clang": {}, "wasm2c": {}}}
}}
"#,
        quoted(&input),
        sha256::hex(&source),
        sha256::hex(&module),
        list(&options.test_defines),
        options.memory_bytes,
        options.scratch_bytes,
        report.table_slots,
        report.functions,
        list(&report.exports),
        quoted(&version("clang", &options.clang)?),
        quoted(&version("wasm2c", &options.wasm2c)?),
    );
    // Only what passed every check gets here. A reader between the two sees a digest that does not match, and refuses.
    fs::create_dir_all(&options.out)?;
    replace(&options.out.join(name), &library)?;
    // Names the library it is about, so a reader notices one that an earlier build left.
    let about = options.out.join("actors.json");
    match &interface {
        Some(typed) => replace(&about, typed.json(&digest).as_bytes())?,
        None if about.exists() => fs::remove_file(&about)?,
        None => {}
    }
    replace(&options.out.join("manifest.json"), manifest.as_bytes())?;
    Ok(format!(r#"{{"sha256": "{digest}", "library": "{name}", "mode": "{mode}"}}"#))
}

fn main() {
    let options = match Options::read(std::env::args().skip(1)) {
        Ok(options) => options,
        Err(why) => {
            eprintln!("{why}\n{USAGE}");
            std::process::exit(64);
        }
    };
    match lower(&options) {
        Ok(summary) => println!("{summary}"),
        Err(Refused(why)) => {
            eprintln!("REFUSED: {why}");
            std::process::exit(2);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn kinds_come_from_the_ir() {
        let actor = |i: usize| format!("define i64 @oreslang_vm_actor_{i}_on_message(i64 %0)\n");
        let kinds = source_kinds(&(actor(1) + &actor(0) + "define i64 @main() {")).unwrap();
        assert!(kinds.actors == 2 && kinds.main);
        assert_eq!(required_exports(kinds).len(), 11);
        assert_eq!(typed_exports(kinds).len(), 6);
        for bad in [String::new(), actor(1), actor(0) + &actor(0), actor(0) + &actor(2)] {
            assert!(source_kinds(&bad).is_err(), "{bad}");
        }
    }

    #[test]
    fn clamps_go_in_one_known_place_or_nowhere() {
        let macros = "#define RANGE_CHECK(a)\n#define CALL_INDIRECT(a)\nwasm_rt_memcpy(&result, MEM_ADDR(a));wasm_rt_memcpy(MEM_ADDR(a));";
        let first = "\nDEFINE_LOAD(i32_load, x)";
        let out = harden_speculation(&format!("{macros}{first}")).unwrap();
        assert!(out.starts_with(macros) && out.ends_with(first) && out.contains(CLAMPS));
        assert!(harden_speculation(macros).is_err());
        assert!(harden_speculation(&format!("{macros}{first}{first}")).is_err());
        assert!(harden_speculation(&format!("{}{first}", macros.replace("CALL_INDIRECT", "OTHER"))).is_err());
        assert!(harden_speculation(&format!("{}{first}", macros.replace("MEM_ADDR", "NEW_ADDR"))).is_err());
    }

    #[test]
    fn tenant_code_is_never_taken_for_the_adapter() {
        let listing = "                 U _w2c_guest_turn\n0000000000000010 T _wasm_rt_trap\n0000000000000020 t _OUTLINED_FUNCTION_0\n\
                       0000000000000030 t w2c_guest_f1\n                 w __gmon_start__\n0000000000000040 t _turn\n";
        let names: Vec<String> = adapter_code(listing).lines().map(|line| line[19..].to_string()).collect();
        assert_eq!(names, ["_wasm_rt_trap", "_turn"]);
    }

    #[test]
    fn a_declared_name_is_a_whole_name() {
        assert_eq!(generated_name("u64 w2c_guest_main(w2c_guest*);", "main").unwrap(), "w2c_guest_main");
        assert!(generated_name("u64 xw2c_guest_main(w2c_guest*);", "main").is_err());
        assert!(generated_name("u64 w2c_guest_mainly(w2c_guest*);", "main").is_err());
    }
}
