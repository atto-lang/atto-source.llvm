//! `--emit-coverage-nominal-object-v1` and `--emit-profile-nominal-object-v1`:
//! the ordinary program with a counter for each site, or with three for each
//! function, and the atto-coverage v1 map that names them. Keys, positions and
//! counters are those of atto-source.cranelift.
use super::actor_sites::{checked, write_object, Map};
use super::{emit_with, Counters, IrModule};
use crate::nominal_frontend::{entry_sites, CoverSite};
use cranelift_codegen::ir::{
    condcodes::IntCC, types, AtomicRmwOp, InstBuilder, MemFlagsData, Value,
};
use cranelift_frontend::FunctionBuilder;
use cranelift_module::{DataDescription, DataId, Linkage};
use std::{collections::BTreeSet, path::Path};

/// Coverage counters stop here (atto-common-source docs/TOOL_HOOKS_V1.md section 5).
const COVERAGE_MAX: i64 = u32::MAX as i64;
/// The most rows of one CALL_COUNTS_V1 snapshot of atto-profiler.
const PROFILE_MAX_FUNCTIONS: usize = 512;

/// Adds one to counter `site` of the block at `base`.
pub(super) fn count_hit(builder: &mut FunctionBuilder<'_>, base: Value, site: u32) {
    count_to(builder, base, site, COVERAGE_MAX);
}
/// As `count_hit`, for a counter that stops at `limit`.
pub(super) fn count_to(builder: &mut FunctionBuilder<'_>, base: Value, site: u32, limit: i64) {
    let address = builder.ins().iadd_imm_s(base, i64::from(site) * 8);
    let flags = MemFlagsData::trusted();
    // Atomic, because a program may run on several threads. Adding 0 at the
    // limit saturates without a branch.
    let count = builder.ins().atomic_load(types::I64, flags, address);
    let below = builder
        .ins()
        .icmp_imm_u(IntCC::UnsignedLessThan, count, limit);
    let step = builder.ins().uextend(types::I64, below);
    builder
        .ins()
        .atomic_rmw(types::I64, flags, AtomicRmwOp::Add, address, step);
}
/// Exported 64-bit counters, all zero.
fn counter_block(module: &mut IrModule, name: &str, counters: usize) -> Result<DataId, String> {
    let data = module
        .declare_data(name, Linkage::Export, true, false)
        .map_err(|e| e.to_string())?;
    let mut zeroed = DataDescription::new();
    zeroed.define_zeroinit(counters * 8);
    zeroed.set_align(8);
    module
        .define_data(data, &zeroed)
        .map_err(|e| e.to_string())?;
    Ok(data)
}

/// The sites that `keep` names, in the order of their keys, which is that of the map.
fn ordered(
    sites: &[CoverSite],
    keep: impl Fn(&CoverSite) -> bool,
    refused: &str,
) -> Result<Vec<usize>, String> {
    let mut order: Vec<usize> = (0..sites.len()).filter(|&i| keep(&sites[i])).collect();
    order.sort_unstable_by(|&a, &b| sites[a].key.cmp(&sites[b].key));
    if order.windows(2).any(|w| sites[w[0]].key == sites[w[1]].key) {
        return Err(format!("{refused}: two functions share a name and arity"));
    }
    Ok(order)
}

/// Writes the object that counts sites to `output` and returns its map.
pub(crate) fn coverage(source: &str, unit: &str, output: &Path) -> Result<String, String> {
    let (program, inventory) = checked(source, unit)?;
    let sites = inventory.sites;
    let order = ordered(&sites, |_| true, "E_COVERAGE_UNSUPPORTED")?;
    let mut counter_of = vec![0; sites.len()];
    for (counter, &site) in order.iter().enumerate() {
        counter_of[site] = counter as u32;
    }
    let ir = emit_with(&program, false, |module| {
        let block = counter_block(module, "atto_cov_counters_v1", order.len())?;
        Ok(Counters::At(block, &counter_of))
    })?;
    write_object(&ir, output)?;
    let rows = order
        .iter()
        .map(|&i| (&sites[i], sites[i].function.as_str()));
    Map {
        source,
        unit,
        output,
        mode: "atto-coverage-config-v1;mode=full",
        abi: "counter-abi=atto_cov_counters_v1",
    }
    .text(rows)
}

/// Writes the object that counts calls to `output` and returns its map: row `i`
/// has the counters `3 * i` (entered), `3 * i + 1` (returned) and `3 * i + 2` (failed).
pub(crate) fn calls(source: &str, unit: &str, output: &Path) -> Result<String, String> {
    let (program, inventory) = checked(source, unit)?;
    let (sites, signatures) = (inventory.sites, inventory.signatures);
    // The hooks of an actor are tasks and its members have no function.
    if program.uses_cli || program.root_suspends || !program.tasks.is_empty() {
        return Err("E_PROFILE_UNSUPPORTED: actors and other hosted programs".into());
    }
    let order = ordered(
        &sites,
        |site| site.kind == "function",
        "E_PROFILE_UNSUPPORTED",
    )?;
    if order.len() > PROFILE_MAX_FUNCTIONS {
        return Err(format!(
            "E_PROFILE_UNSUPPORTED: more than {PROFILE_MAX_FUNCTIONS} functions"
        ));
    }
    let mut row_of = vec![None; sites.len()];
    for (row, &site) in order.iter().enumerate() {
        row_of[site] = Some(row as u32);
    }
    let rows: Vec<Option<u32>> = entry_sites(&program, &sites)
        .iter()
        .map(|entry| entry.and_then(|site| row_of[site]))
        .collect();
    // A function without counters reads as "never called". That is so for a
    // generic one without a copy, and for no other.
    let placed: BTreeSet<u32> = rows.iter().flatten().copied().collect();
    let unused = |key: &str| {
        signatures
            .iter()
            .any(|one| one.function == key && one.generic)
    };
    for (row, &site) in order.iter().enumerate() {
        if !placed.contains(&(row as u32)) && !unused(&sites[site].key) {
            return Err("E_PROFILE_INVENTORY: a function has no counters (compiler bug)".into());
        }
    }
    let ir = emit_with(&program, false, |module| {
        let block = counter_block(module, "atto_prof_calls_v1", order.len() * 3)?;
        Ok(Counters::Calls(block, &rows))
    })?;
    write_object(&ir, output)?;
    let rows = order.iter().map(|&i| (&sites[i], sites[i].key.as_str()));
    Map {
        source,
        unit,
        output,
        mode: "atto-profile-config-v1;mode=calls",
        abi: "counter-abi=atto_prof_calls_v1",
    }
    .text(rows)
}
