//! `--emit-debug-nominal-object-v1`: the ordinary program, except that each
//! spawn, send, failure, caught failure and wait of a general actor or of `main`
//! tells the runtime which statement it is (docs/ACTOR_EVENTS_V1.md), and the
//! atto-coverage v1 map of those statements.
//! The map names the object and not its IR, because that is what the build
//! receipt of a linked program names.
use super::{emit, emit_with, Counters, SiteRow};
use crate::nominal_frontend::{actor_sites, parse, parse_covered, CoverSite};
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

fn lower(source: &str, unit: &str) -> Result<Sited, String> {
    if !logical_unit(unit) {
        return Err("E_ARGS: invalid logical unit".into());
    }
    // Debugging never accepts more than the ordinary command does.
    let plain = emit(&parse(source, &[])?)?;
    let (program, inventory) = parse_covered(source)?;
    if emit_with(&program, false, |_| Ok(Counters::Skipped))? != plain {
        return Err("E_COVERAGE_INVENTORY: sites changed the program (compiler bug)".into());
    }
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
fn object(ir: &str, output: &Path) -> Result<(), String> {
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
    object(&ir, output)?;
    let read = |path: &Path| std::fs::read(path).map_err(|e| format!("E_OUTPUT: {e}"));
    let version = Command::new("clang")
        .arg("--version")
        .output()
        .map_err(|e| format!("E_CLANG: {e}"))?;
    let config = format!(
        "atto-debug-config-v1;mode=actor-sites;backend=atto-source.llvm;target=native-nominal-object;site-keys=checked-ordinal-v1;site-abi=atto_source_mail_site_v1,atto_source_mail_fault_v1,atto_source_mail_caught_v1,atto_source_mail_wait_v1;clang-o2={}",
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
    for (row, site) in sites.iter().enumerate() {
        let comma = if row == 0 { "" } else { "," };
        write!(
            map,
            r#"{comma}{{"semantic_id":"{unit}::{}","kind":"{}","symbol":"{}","file":"{unit}","line":{},"column":{}}}"#,
            site.key, site.kind, site.function, site.line, site.column
        )
        .map_err(|e| e.to_string())?;
    }
    map.push_str("]}\n");
    Ok(map)
}

/// `--instrument-capabilities` of this command (schema
/// atto.tool-hooks.capabilities.v1). `oreslang-llvmc` has a manifest of its own.
pub(crate) fn capabilities() -> String {
    const UNSUPPORTED: [&str; 18] = [
        "fn.enter",
        "fn.exit.normal",
        "fn.exit.throw",
        "fn.exit.raise",
        "fn.exit.cancel",
        "stmt",
        "branch.arm",
        "branch.else_implicit",
        "call",
        "alloc",
        "free",
        "error.recover",
        "cleanup.defer",
        "cleanup.finally",
        "boundary.http",
        "boundary.tcp",
        "boundary.file",
        "boundary.db",
    ];
    let supported = r#"{"debugger": "supported", "*": "unsupported"}"#;
    let partial = r#"{"debugger": "partial", "*": "unsupported"}"#;
    let mut hooks = format!(
        r#"    "actor.spawn": {supported},
    "actor.send": {supported},
    "actor.receive": {partial},
    "actor.exit": {partial},
    "actor.restart": {partial},
    "fn.exit.panic": {partial},
    "task.suspend": {partial},
    "task.resume": {partial},
    "error.throw": {partial},
    "error.raise": {partial},
    "error.catch": {supported}"#
    );
    for hook in UNSUPPORTED {
        hooks += &format!(",\n    \"{hook}\": \"unsupported\"");
    }
    format!(
        r#"{{
  "schema": "atto.tool-hooks.capabilities.v1",
  "backend": "atto-source.llvm",
  "compiler_version": "{}",
  "contract": "atto.tool-hooks.v1",
  "scope": "atto-llvm, nominal programs; index and coverage belong to oreslang-llvmc, which has its own manifest; an object for debugging (--emit-debug-nominal-object-v1) names the statement of each spawn and send, the statement and reason of each failure of an actor or of main, where such a failure is caught, and where an actor or main waits, in the actor events that the native runtime records on request, and atto-debugger adds the identity of the build; it takes one source without imports, and refuses what nominal coverage refuses; receives, restarts and ends name the actor but no site, and the waits of a task are not recorded; no profiler or tracer probes are emitted",
  "flags": {{"debugger": "--emit-debug-nominal-object-v1 SOURCE.atto UNIT MAP.json -o OUTPUT.o"}},
  "tools": {{
    "index": {{"modes": [], "level": "L0"}},
    "coverage": {{"modes": [], "level": "L0"}},
    "profiler": {{"modes": [], "level": "L0"}},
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
