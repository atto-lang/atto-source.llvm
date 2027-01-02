//! `--emit-debug-nominal-object-v1`: the ordinary program, except that each
//! spawn, send, failure, caught failure and wait of a general actor or of `main`
//! tells the runtime which statement it is (docs/ACTOR_EVENTS_V1.md), and the
//! atto-coverage v1 map of those statements.
//! The map names the object and not its IR, because that is what the build
//! receipt of a linked program names.
use super::{emit, emit_with, Counters, SiteRow};
use crate::nominal_frontend::{actor_sites, parse, parse_covered, CoverSite, Inventory, Program};
use crate::sha256::{hex_digest, sha256};
use cranelift_module::{DataDescription, Linkage, Module};
use std::{fmt::Write as _, io::Write as _, path::Path, process::Command, process::Stdio};

/// The IR for debugging, and its statements in the order of their rows.
struct Sited {
    ir: String,
    sites: Vec<CoverSite>,
}

/// A logical identity is not a physical file name.
fn logical_unit(unit: &str) -> bool {
    !unit.contains([':', '\\', '"'])
        && !unit.chars().any(char::is_control)
        && unit
            .split('/')
            .all(|part| !part.is_empty() && part != "." && part != "..")
}

/// The program with its sites. Without what stands for them it is exactly the
/// program of the ordinary command.
pub(super) fn checked(source: &str, unit: &str) -> Result<(Program, Inventory), String> {
    if !logical_unit(unit) {
        return Err("E_ARGS: invalid logical unit".into());
    }
    // This never accepts more than the ordinary command does.
    let plain = emit(&parse(source, &[])?)?;
    let (program, inventory) = parse_covered(source)?;
    if emit_with(&program, false, |_| Ok(Counters::Skipped))? != plain {
        return Err("E_COVERAGE_INVENTORY: sites changed the program (compiler bug)".into());
    }
    Ok((program, inventory))
}

fn lower(source: &str, unit: &str) -> Result<Sited, String> {
    let (program, inventory) = checked(source, unit)?;
    let (sites, says) = (inventory.sites, inventory.says);
    let mut order: Vec<usize> = actor_sites(&program, &sites)?
        .into_iter()
        .map(|site| site as usize)
        .collect();
    if order.is_empty() {
        return Err("E_DEBUG_UNSUPPORTED: no spawn or send of a general actor".into());
    }
    order.sort_unstable_by(|&a, &b| sites[a].key.cmp(&sites[b].key));
    if order.windows(2).any(|w| sites[w[0]].key == sites[w[1]].key) {
        return Err("E_DEBUG_UNSUPPORTED: two functions share a name and arity".into());
    }
    let mut rows: Vec<_> = sites
        .iter()
        .map(|site| match site.is_catch() {
            true => SiteRow::Catch,
            false => SiteRow::None,
        })
        .collect();
    let mut list = format!("atto-actor-sites-v1\n{}\n", hex_digest(source.as_bytes()));
    for (row, &at) in order.iter().enumerate() {
        rows[at] = SiteRow::Statement(row as u32);
        let site = &sites[at];
        list += &format!("{unit}::{}\t{}\t{}\n", site.key, site.line, site.column);
    }
    let digest = sha256(list.as_bytes());
    let ir = emit_with(&program, false, |module| {
        let name = "atto_source_mail_sites_v1";
        let list = module
            .declare_data(name, Linkage::Local, false, false)
            .map_err(|e| e.to_string())?;
        let mut data = DataDescription::new();
        data.define(digest.into());
        module.define_data(list, &data).map_err(|e| e.to_string())?;
        Ok(Counters::Sites(list, &rows, says))
    })?;
    let mut sites: Vec<_> = sites.into_iter().map(Some).collect();
    let sites = order.iter().filter_map(|&at| sites[at].take()).collect();
    Ok(Sited { ir, sites })
}

/// Machine code for this host, as a user would compile the IR.
pub(super) fn write_object(ir: &str, output: &Path) -> Result<(), String> {
    let mut clang = Command::new("clang")
        .args(["-Wno-override-module", "-O2", "-c", "-x", "ir", "-", "-o"])
        .arg(output)
        .stdin(Stdio::piped())
        .spawn()
        .map_err(|e| format!("E_CLANG: {e}"))?;
    let mut input = clang.stdin.take().ok_or("E_CLANG: no input")?;
    let written = input.write_all(ir.as_bytes());
    drop(input);
    let status = clang.wait().map_err(|e| format!("E_CLANG_WAIT: {e}"))?;
    if !status.success() {
        return Err(format!("E_CLANG: compilation failed ({status})"));
    }
    written.map_err(|e| format!("E_CLANG_INPUT: {e}"))
}

/// Writes the object to `output` and returns its map.
pub(crate) fn compile(source: &str, unit: &str, output: &Path) -> Result<String, String> {
    let Sited { ir, sites } = lower(source, unit)?;
    write_object(&ir, output)?;
    Map {
        source,
        unit,
        output,
        mode: "atto-debug-config-v1;mode=actor-sites",
        abi: "site-abi=atto_source_mail_site_v1,atto_source_mail_fault_v1,atto_source_mail_caught_v1,atto_source_mail_wait_v1",
    }
    .text(sites.iter().map(|site| (site, site.function.as_str())))
}

/// The atto-coverage v1 map of the object that was written to `output`.
pub(super) struct Map<'a> {
    pub(super) source: &'a str,
    pub(super) unit: &'a str,
    pub(super) output: &'a Path,
    /// What the object was made for, and how it says so.
    pub(super) mode: &'a str,
    pub(super) abi: &'a str,
}
impl Map<'_> {
    /// Each row is a site and the name of its function.
    pub(super) fn text<'s>(self, rows: impl Iterator<Item = (&'s CoverSite, &'s str)>) -> Result<String, String> {
        let Self { source, unit, output, mode, abi } = self;
        let read = |path: &Path| std::fs::read(path).map_err(|e| format!("E_OUTPUT: {e}"));
        let version = Command::new("clang")
            .arg("--version")
            .output()
            .map_err(|e| format!("E_CLANG: {e}"))?;
        let config = format!(
            "{mode};backend=atto-source.llvm;target=native-nominal-object;site-keys=checked-ordinal-v1;{abi};clang-o2={}",
            hex_digest(&version.stdout)
        );
        let compiler = std::env::current_exe().map_err(|e| format!("E_OUTPUT: {e}"))?;
        let mut map = format!(
            r#"{{"version":1,"build":{{"source_tree":"sha256:{}","artifact_sha256":"{}","compiler_sha256":"{}","config_sha256":"{}","backend":"atto-source.llvm","target":"{}-nominal-object"}},"sites":["#,
            hex_digest(source.as_bytes()),
            hex_digest(&read(output)?),
            hex_digest(&read(&compiler)?),
            hex_digest(config.as_bytes()),
            std::env::consts::ARCH,
        );
        for (row, (site, function)) in rows.enumerate() {
            let comma = if row == 0 { "" } else { "," };
            write!(
                map,
                r#"{comma}{{"semantic_id":"{unit}::{}","kind":"{}","symbol":"{function}","file":"{unit}","line":{},"column":{}}}"#,
                site.key, site.kind, site.line, site.column
            )
            .map_err(|e| e.to_string())?;
        }
        map.push_str("]}\n");
        Ok(map)
    }
}

/// `--instrument-capabilities` of this command (schema
/// atto.tool-hooks.capabilities.v1). `oreslang-llvmc` has a manifest of its own.
pub(crate) fn capabilities() -> String {
    const UNSUPPORTED: [&str; 9] = [
        "fn.exit.raise",
        "fn.exit.cancel",
        "alloc",
        "free",
        "error.recover",
        "boundary.http",
        "boundary.tcp",
        "boundary.file",
        "boundary.db",
    ];
    // What the index, coverage, the profiler and the debugger have of each hook.
    const HOOKS: [(&str, [&str; 4]); 20] = [
        ("fn.enter", ["partial", "supported", "supported", ""]),
        ("fn.exit.normal", ["", "", "supported", ""]),
        ("fn.exit.throw", ["", "", "partial", ""]),
        ("fn.exit.panic", ["", "", "partial", "partial"]),
        ("stmt", ["partial", "supported", "", ""]),
        ("branch.arm", ["partial", "supported", "", ""]),
        ("branch.else_implicit", ["", "supported", "", ""]),
        ("call", ["partial", "", "", ""]),
        ("actor.spawn", ["partial", "", "", "supported"]),
        ("actor.send", ["partial", "", "", "supported"]),
        ("actor.receive", ["", "", "", "partial"]),
        ("actor.exit", ["", "", "", "partial"]),
        ("actor.restart", ["", "", "", "partial"]),
        ("task.suspend", ["", "", "", "partial"]),
        ("task.resume", ["", "", "", "partial"]),
        ("error.throw", ["", "supported", "", "partial"]),
        ("error.raise", ["", "supported", "", "partial"]),
        ("error.catch", ["", "supported", "", "supported"]),
        ("cleanup.defer", ["", "supported", "", ""]),
        ("cleanup.finally", ["", "supported", "", ""]),
    ];
    let hook = |(hook, levels): &(&str, [&str; 4])| {
        let tools = ["index", "coverage", "profiler", "debugger"];
        let levels = tools.iter().zip(levels).filter(|(_, level)| !level.is_empty());
        let levels: String = levels.map(|(tool, level)| format!("\"{tool}\": \"{level}\", ")).collect();
        format!("    \"{hook}\": {{{levels}\"*\": \"unsupported\"}}")
    };
    let mut hooks = HOOKS.iter().map(hook).collect::<Vec<_>>().join(",\n");
    for hook in UNSUPPORTED {
        hooks += &format!(",\n    \"{hook}\": \"unsupported\"");
    }
    format!(
        r#"{{
  "schema": "atto.tool-hooks.capabilities.v1",
  "backend": "atto-source.llvm",
  "compiler_version": "{}",
  "contract": "atto.tool-hooks.v1",
  "scope": "atto-llvm, nominal programs (oreslang-llvmc has its own manifest); index facts (--check SOURCE --index FILE --index-unit UNIT) hold functions and actor members, parameters, locals, references, value flows, guards, statement sites and resolved calls, spawns, sends and built-in calls with positions, also of sources with imports, modules or no main; coverage compiles counters into the object of one source without imports, with classes, actors, enums, options, loops, match, tasks, try and generic declarations (--emit-coverage-nominal-object-v1), and refuses what has no counter yet with E_COVERAGE_UNSUPPORTED; the profiler counts calls, normal exits and failing exits of programs without actors or other hosted parts (--emit-profile-nominal-object-v1), without telling a throw from a checked failure; an object for debugging (--emit-debug-nominal-object-v1) names the statement of each spawn and send, the statement and reason of each failure of an actor or of main, where such a failure is caught, and where an actor or main waits, in the actor events that the native runtime records on request, and atto-debugger adds the identity of the build; it takes one source without imports, and refuses what nominal coverage refuses; receives, restarts and ends name the actor but no site, and the waits of a task are not recorded; no tracer probes are emitted",
  "flags": {{"index": "--check SOURCE.atto --index FILE --index-unit UNIT", "coverage": "--emit-coverage-nominal-object-v1 SOURCE.atto UNIT MAP.json -o OUTPUT.o", "profiler": "--emit-profile-nominal-object-v1 SOURCE.atto UNIT MAP.json -o OUTPUT.o", "debugger": "--emit-debug-nominal-object-v1 SOURCE.atto UNIT MAP.json -o OUTPUT.o"}},
  "tools": {{
    "index": {{"modes": ["aot"], "level": "L1"}},
    "coverage": {{"modes": ["aot"], "level": "L1"}},
    "profiler": {{"modes": ["aot"], "level": "L1"}},
    "debugger": {{"modes": ["aot_dormant"], "level": "L1"}},
    "tracer": {{"modes": [], "level": "L0"}}
  }},
  "hooks": {{
{hooks}
  }}
}}
"#,
        env!("CARGO_PKG_VERSION")
    )
}
