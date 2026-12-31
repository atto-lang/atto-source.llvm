//! Minimal read-only C-ABI debug probe declarations for `--emit-debug-probes`.
//!
//! When `--emit-debug-probes` is NOT passed, none of these declarations or calls
//! are emitted into LLVM IR (strict zero-overhead default). When enabled, the
//! emitted IR references the C-ABI hooks defined in `runtime/debug_probes_v1.h`.

/// LLVM IR type and extern function declarations matching `runtime/debug_probes_v1.h`.
pub fn llvm_ir_prelude() -> &'static str {
    "; Semantic debugger v1 read-only C-ABI probe hooks (--emit-debug-probes).\n\
     %AttoDbgAllocEvent = type { i64, i64, i64, i32, i64, i64 }\n\
     declare void @__atto_dbg_on_alloc(ptr)\n\
     declare void @__atto_dbg_on_reclaim(i64, i32)\n\
     declare void @__atto_dbg_on_actor_enter(i64, i64)\n\
     declare void @__atto_dbg_safepoint(i32)\n\n"
}

/// Format a safepoint probe call for a deterministic static site ID.
pub fn safepoint_call(pc_site_id: u32) -> String {
    format!("call void @__atto_dbg_safepoint(i32 {pc_site_id})")
}

/// Format an actor-enter probe call for an LLVM `i64` actor ID and `i64` tenant VM ID.
pub fn actor_enter_call(actor_id_ir: &str, tenant_vm_id_ir: &str) -> String {
    format!("call void @__atto_dbg_on_actor_enter(i64 {actor_id_ir}, i64 {tenant_vm_id_ir})")
}
