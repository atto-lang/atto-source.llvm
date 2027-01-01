//! Lowers tenant source or Wasm to a loadable guest library for an in-process tenant VM.
//!
//! `.atto -> LLVM IR -> wasm32 -> ADMIT -> wasm2c -> clang -> guest library + manifest`
//!
//! This tool, not the host, is the security boundary: it is what makes the addressing rule true of tenant code. It fails
//! closed. Anything it cannot positively recognize is refused, and tenant input cannot reach a tool without a time and
//! memory limit, because it would otherwise be able to stall the service or exhaust memory while being compiled.
//!
//! Run it on a machine or under a sandbox you are willing to lose: clang and wasm2c parse data the tenant chose. Its output
//! is pinned by digest, and only that digest should be loaded.
mod admit;
mod sha256;
mod tools;

use admit::{admit, Report, HOST_IMPORTS, MAX_MODULE_BYTES, PAGE};
use std::collections::BTreeSet;
use std::fs;
use std::path::{Path, PathBuf};
use tools::Limits;

/// The input is not something this pipeline will lower.
#[derive(Debug)]
pub struct Refused(pub String);
impl From<std::io::Error> for Refused {
    fn from(error: std::io::Error) -> Self {
        Self(error.to_string())
    }
}
pub fn refuse<T>(why: impl Into<String>) -> Result<T, Refused> {
    Err(Refused(why.into()))
}

// Part of this tool, so that a guest can not be built with an adapter or clamps of another version.
const ADAPTER: &str = include_str!("../../guest_adapter.c");
const CLAMPS: &str = include_str!("../../guest_speculation.h");
const GUEST_ABI: &str = include_str!("../../../../src/main/cpp/oreslang/runtime/TenantVmGuestAbi.h");

const MAX_MEMORY_BYTES: u64 = 256 << 20;
const MAX_FRAME_BYTES: u64 = 512 << 10; // half of the carrier's guard, so one frame can never step over it
const MACOS: bool = cfg!(target_os = "macos");

/// Leaf functions lowered code may call. Each is reentrant and takes no lock, so a kill landing inside one leaves nothing
/// behind. Anything else in the library's imports refuses the build.
const ALLOWED_IMPORTS: &str = "
    memcpy memmove memset memcmp __memcpy_chk __memmove_chk __memset_chk bzero
    ceil ceilf floor floorf trunc truncf nearbyint nearbyintf rint rintf
    sqrt sqrtf fabs fabsf copysign copysignf fmin fminf fmax fmaxf
    __cxa_finalize __cxa_atexit dyld_stub_binder __gmon_start__ _ITM_deregisterTMCloneTable _ITM_registerTMCloneTable";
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
    wasm_rt_include: String,
    compiler: String,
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
  --compiler FILE           oreslang-llvmc, for .atto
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
            wasm_rt_include: String::new(),
            compiler: "oreslang-llvmc".into(),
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

/// A new folder that only this user can enter, removed at the end.
struct Work(PathBuf);
impl Work {
    fn new() -> Result<Self, Refused> {
        use std::os::unix::fs::DirBuilderExt;
        for attempt in 0..100 {
            let now =
                std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map_or(0, |time| time.as_nanos());
            let path = std::env::temp_dir().join(format!("tenant-vm-lower-{}-{now:x}-{attempt}", std::process::id()));
            match fs::DirBuilder::new().mode(0o700).create(&path) {
                Ok(()) => return Ok(Self(path)),
                Err(error) if error.kind() == std::io::ErrorKind::AlreadyExists => {}
                Err(error) => return refuse(format!("cannot make a work folder: {error}")),
            }
        }
        refuse("cannot make a work folder")
    }

    fn file(&self, name: &str) -> String {
        format!("{}/{name}", self.0.display())
    }
}
impl Drop for Work {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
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

fn required_exports(kinds: Option<Kinds>) -> Vec<String> {
    let Some(kinds) = kinds else { return vec!["turn".into()] };
    let actor = |i| ACTOR_EXPORTS.iter().map(move |name| format!("oreslang_vm_actor_{i}_{name}"));
    (0..kinds.actors).flat_map(actor).chain(kinds.main.then(|| "main".into())).collect()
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
            link.extend(required_exports(Some(kinds)).iter().map(|name| format!("--export={name}")));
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

/// Names in sections that stay writable. Function-pointer tables in position-independent code are in relocated read-only
/// sections, which the symbol type alone cannot tell apart.
fn writable_symbols(listing: &str) -> Vec<&str> {
    let mut names = Vec::new();
    for line in listing.lines() {
        let words: Vec<&str> = line.split_whitespace().collect();
        let Some(&last) = words.last() else { continue };
        if MACOS {
            let Some((_, section)) = line.split_once("(__DATA") else { continue };
            let section = section.split(')').next().unwrap_or("").split_once(',').map_or("", |(_, section)| section);
            let name = last.strip_prefix('_').unwrap_or(last);
            let local = ["l_", "L", ".L", "ltmp"].iter().any(|start| name.starts_with(start));
            if ["__data", "__bss", "__common"].iter().any(|writable| section.starts_with(writable)) && !local {
                names.push(name);
            }
        } else if words.len() >= 4 {
            let section = words[words.len() - 3];
            let writable = [".data", ".bss", ".tdata", ".tbss", "COMMON"].contains(&section)
                || [".data.", ".bss.", ".tdata.", ".tbss."].iter().any(|start| section.starts_with(start));
            // A section also has a symbol of its own.
            if writable && !section.starts_with(".data.rel.ro") && last != section {
                names.push(last);
            }
        }
    }
    names
}

fn imports(listing: &str) -> Vec<&str> {
    let names = listing.lines().filter_map(|line| line.split_whitespace().last());
    names
        .map(|name| {
            let bare = name.split('@').next().unwrap_or(name);
            if MACOS {
                bare.strip_prefix('_').unwrap_or(bare)
            } else {
                bare
            }
        })
        .collect()
}

/// The build must contain exactly what the adapter says it does: no surprises from wasm2c.
fn check_library(options: &Options, objects: &[String], library: &str) -> Result<(), Refused> {
    let listing = options.limits.text("nm", &options.nm, &[if MACOS { "-g" } else { "-D" }, "-u", library])?;
    let bad: BTreeSet<&str> = imports(&listing)
        .into_iter()
        .filter(|name| !ALLOWED_IMPORTS.split_whitespace().any(|allowed| allowed == *name))
        .collect();
    if !bad.is_empty() {
        let names: Vec<&str> = bad.into_iter().collect();
        return refuse(format!("lowered code imports something it must not: {}", names.join(", ")));
    }
    for object in objects {
        let listing = if MACOS {
            options.limits.text("nm", &options.nm, &["-m", object])?
        } else {
            options.limits.text("objdump", &options.objdump, &["-t", object])?
        };
        if let Some(name) = writable_symbols(&listing).into_iter().find(|name| *name != ALLOWED_WRITABLE_SYMBOL) {
            return refuse(format!("writable global {name} in lowered code: it would be shared between tenants"));
        }
        let symbols = options.limits.text("nm", &options.nm, &[object])?;
        if ["__tls_get_addr", "_tlv_bootstrap", " TLS", " tLS", ".tbss", ".tdata"]
            .iter()
            .any(|mark| symbols.contains(mark))
        {
            return refuse("thread-local storage in lowered code: it can allocate during a turn");
        }
    }
    Ok(())
}

fn compile(options: &Options, work: &Work, report: &Report, source: bool) -> Result<String, Refused> {
    let file = |name: &str| work.file(name);
    fs::create_dir_all(file("oreslang/runtime"))?;
    fs::write(file("oreslang/runtime/TenantVmGuestAbi.h"), GUEST_ABI)?;
    fs::write(file("guest_adapter.c"), ADAPTER)?;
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
    if source {
        flags.push("-DORES_VM_SOURCE_ACTOR=1".into());
    }
    flags.extend(options.test_defines.iter().map(|define| format!("-D{define}")));
    let mut objects = Vec::new();
    for (name, from) in [("guest", "guest.c"), ("adapter", "guest_adapter.c")] {
        let object = file(&format!("{name}.o"));
        let mut arguments = flags.clone();
        arguments.extend(["-c".into(), file(from), "-o".into(), object.clone()]);
        options.limits.run(&format!("lower {name}"), &options.clang, &arguments)?;
        objects.push(object);
    }
    let name = library_name();
    let link = if MACOS {
        format!("-dynamiclib -Wl,-undefined,error -Wl,-install_name,{name}")
    } else {
        "-shared -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack -Wl,--no-undefined".into()
    };
    let library = file(name);
    let mut arguments: Vec<&str> = link.split_whitespace().collect();
    arguments.extend(["-o", &library]);
    arguments.extend(objects.iter().map(String::as_str));
    options.limits.run("link", &options.clang, &arguments)?;
    check_library(options, &objects, &library)?;
    Ok(library)
}

fn library_name() -> &'static str {
    if MACOS {
        "guest.dylib"
    } else {
        "guest.so"
    }
}

fn quoted(text: &str) -> String {
    let mut out = String::from("\"");
    for c in text.chars() {
        match c {
            '"' | '\\' => out.extend(['\\', c]),
            c if (c as u32) < 0x20 => out.push_str(&format!("\\u{:04x}", c as u32)),
            c => out.push(c),
        }
    }
    out + "\""
}
fn list<'a>(items: impl IntoIterator<Item = &'a String>) -> String {
    let items: Vec<String> = items.into_iter().map(|item| quoted(item)).collect();
    format!("[{}]", items.join(", "))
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
    let (module, kinds) = to_wasm(options, &work, &source)?;
    let report = admit(&module, &required_exports(kinds), options.memory_bytes)?;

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
            let names: Result<Vec<String>, Refused> = ACTOR_EXPORTS
                .iter()
                .map(|name| generated_name(&header, &format!("oreslang_vm_actor_{i}_{name}")))
                .collect();
            lines += &format!("ORES_VM_ACTOR({i}, {})\n", names?.join(", "));
        }
        if kinds.main {
            lines += &format!("ORES_VM_MAIN({}, {})\n", kinds.actors, generated_name(&header, "main")?);
        }
        fs::write(work.file("kinds.inc"), lines)?;
    }
    let library = fs::read(compile(options, &work, &report, kinds.is_some())?)?;
    let digest = sha256::hex(&library);
    let version = |name: &str, tool: &str| -> Result<String, Refused> {
        let text = String::from_utf8_lossy(&options.limits.run(name, tool, &["--version"])?).into_owned();
        Ok(text.lines().next().unwrap_or("").to_string())
    };
    let input = options.input.file_name().map(|name| name.to_string_lossy().into_owned()).unwrap_or_default();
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
    replace(&options.out.join("manifest.json"), manifest.as_bytes())?;
    Ok(format!(r#"{{"sha256": "{digest}", "library": "{name}", "mode": "{mode}"}}"#))
}

/// A process that has the old library mapped keeps it.
fn replace(path: &Path, contents: &[u8]) -> Result<(), Refused> {
    let new = path.with_extension(format!("new-{}", std::process::id()));
    fs::write(&new, contents)?;
    Ok(fs::rename(&new, path)?)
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
        assert_eq!(required_exports(Some(kinds)).len(), 11);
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
    fn finds_writable_symbols() {
        let (listing, want) = if MACOS {
            ("0010 (__DATA,__data) non-external _g_bad\n0020 (__DATA,__bss) external _g_host\n0030 (__TEXT,__text) external _f\n0040 (__DATA_CONST,__const) non-external _table\n", vec!["g_bad", "g_host"])
        } else {
            ("0000 l    d  .data\t0000 .data\n0000 l     O .data\t0008 g_bad\n0000 l     O .bss.g_host\t0008 g_host\n0000 l     O .data.rel.ro.t\t0008 t\n0000 g     F .text\t0010 f\n", vec!["g_bad", "g_host"])
        };
        assert_eq!(writable_symbols(listing), want);
    }

    #[test]
    fn a_declared_name_is_a_whole_name() {
        assert_eq!(generated_name("u64 w2c_guest_main(w2c_guest*);", "main").unwrap(), "w2c_guest_main");
        assert!(generated_name("u64 xw2c_guest_main(w2c_guest*);", "main").is_err());
        assert!(generated_name("u64 w2c_guest_mainly(w2c_guest*);", "main").is_err());
    }

    #[test]
    fn text_is_quoted_for_json() {
        assert_eq!(quoted("a\"b\\c\n"), r#""a\"b\\c\u000a""#);
    }
}
