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

// ---------------------------------------------------------------- line sites
//
// Each statement of a probed build gets a guard: one relaxed byte load and a
// branch. An agent in the process sets the byte to arm a line while the program
// runs. Nothing is patched and nothing is recompiled. `runtime/debug_probes_v1.h`
// documents the layout of every structure emitted here.

/// Scalars copied out at one site. Later names are dropped, never misreported.
pub const MAX_FIELDS: usize = 64;

use atto_compiler::{ast::Type, diag::Pos};

pub const START_CALL: &str = "  call void @__atto_dbg_start_v1(ptr @__atto_dbg_image_v1)\n";
pub const NO_FRAMES: &str = "  store ptr null, ptr @__atto_dbg_top\n";
pub const FRAME_LEAVE: &str = "store ptr %dbg_prev, ptr @__atto_dbg_top";

/// The source a probed build was compiled from.
#[derive(Clone, Copy)]
pub struct Source<'a> { pub file: &'a str, pub text: &'a str }

struct Site { kind: String, symbol: String, arity: usize, line: u32, fields: Vec<(String, &'static str)> }

#[derive(Default)]
pub struct Image { sites: Vec<Site> }

/// `locals` is how many locals the function has: no site can show more.
pub fn frame_enter(entry_site: usize, locals: usize) -> Vec<String> {
    vec![
        "%dbg_frame = alloca { ptr, i32, i32 }".into(),
        format!("%dbg_values = alloca [{} x i64]", locals.clamp(1, MAX_FIELDS)),
        "%dbg_prev = load ptr, ptr @__atto_dbg_top".into(),
        "store ptr %dbg_prev, ptr %dbg_frame".into(),
        "%dbg_function = getelementptr { ptr, i32, i32 }, ptr %dbg_frame, i32 0, i32 1".into(),
        format!("store i32 {entry_site}, ptr %dbg_function"),
        "%dbg_current = getelementptr { ptr, i32, i32 }, ptr %dbg_frame, i32 0, i32 2".into(),
        "store ptr %dbg_frame, ptr @__atto_dbg_top".into(),
    ]
}

pub fn site_guard(site: usize, hit: &str, go: &str) -> [String; 4] {
    [
        format!("store i32 {site}, ptr %dbg_current"),
        format!("%{hit}_byte = load atomic i8, ptr getelementptr (i8, ptr @__atto_dbg_armed, i64 {site}) monotonic, align 1"),
        format!("%{hit}_on = icmp ne i8 %{hit}_byte, 0"),
        format!("br i1 %{hit}_on, label %{hit}, label %{go}, !prof !{{!\"branch_weights\", i32 1, i32 1048575}}"),
    ]
}

pub fn fire_call(site: usize, values: usize) -> String {
    format!("call void @__atto_dbg_fire_v1(i32 {site}, ptr %dbg_values, i32 {values}, ptr %dbg_frame) cold")
}

/// The first statement of a body, also inside a leading `block { ... }`.
pub fn first_site(body: &[atto_compiler::check::TStmt]) -> Option<(Pos, &[(String, u32, Type)])> {
    use atto_compiler::check::TStmt;
    body.iter().find_map(|s| match s {
        TStmt::DebugSite { pos, visible } => Some((*pos, visible.as_slice())),
        TStmt::Block(nested) => first_site(nested),
        _ => None,
    })
}

/// Remove line sites from a body whose positions belong to another file.
pub fn strip_sites(body: &mut Vec<atto_compiler::check::TStmt>) {
    use atto_compiler::check::TStmt;
    body.retain(|s| !matches!(s, TStmt::DebugSite { .. }));
    for stmt in body {
        match stmt {
            TStmt::If(arms, other) => {
                for (_, nested) in arms { strip_sites(nested); }
                if let Some(nested) = other { strip_sites(nested); }
            }
            TStmt::Loop { body, update, .. } => { strip_sites(body); strip_sites(update); }
            TStmt::ForIn { body, .. } | TStmt::Block(body) => strip_sites(body),
            _ => {}
        }
    }
}

fn json(text: &str) -> String {
    let mut out = String::from("\"");
    for c in text.chars() {
        match c {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            c if c < ' ' => out.push_str(&format!("\\u{:04x}", c as u32)),
            c => out.push(c),
        }
    }
    out.push('"');
    out
}

impl Image {
    pub fn next_site(&self) -> usize { self.sites.len() }

    pub fn add(&mut self, kind: &str, symbol: &str, arity: usize, line: u32, fields: Vec<(String, &'static str)>) -> usize {
        self.sites.push(Site { kind: kind.into(), symbol: symbol.into(), arity, line, fields });
        self.sites.len() - 1
    }

    /// The site table as JSON, in the shape `atto-debug-proto` reads. Statement
    /// ids follow atto.tool-hooks.v1: `<function>/<arity>/site/<n>`.
    fn manifest(&self, source: Source<'_>) -> String {
        let mut next = std::collections::BTreeMap::<(&str, usize), usize>::new();
        let sites = self.sites.iter().enumerate().map(|(ordinal, s)| {
            let id = if s.kind == "statement" {
                let n = next.entry((&s.symbol, s.arity)).or_default();
                *n += 1;
                format!("{}/{}/site/{}", s.symbol, s.arity, *n - 1)
            } else { format!("{}/{}", s.symbol, s.arity) };
            let fields = s.fields.iter().map(|(name, ty)|
                format!("{{\"name\":{},\"ty\":\"{ty}\"}}", json(name))).collect::<Vec<_>>().join(",");
            format!("{{\"ordinal\":{ordinal},\"semantic_id\":{},\"kind\":\"{}\",\"symbol\":{},\"file\":{},\"line\":{},\"fields\":[{fields}]}}",
                json(&id), s.kind, json(&s.symbol), json(source.file), s.line)
        }).collect::<Vec<_>>().join(",");
        format!("{{\"format\":\"atto-debug-image-v1\",\"compiler\":{},\"file\":{},\"source_sha256\":\"{}\",\"sites\":[{sites}]}}",
            json(concat!("atto-llvm@", env!("CARGO_PKG_VERSION"))), json(source.file),
            crate::sha256::hex_digest(source.text.as_bytes()))
    }

    pub fn into_ir(self, source: Source<'_>) -> String {
        let manifest = self.manifest(source);
        let count = self.sites.len().max(1);
        let mut bytes = String::with_capacity(manifest.len() * 2);
        for b in manifest.bytes() {
            if matches!(b, b' '..=b'~') && b != b'"' && b != b'\\' { bytes.push(b as char); }
            else { bytes.push_str(&format!("\\{b:02X}")); }
        }
        format!(
            "; Line sites: atto-debug-image-v1, see runtime/debug_probes_v1.h.\n\
             declare void @__atto_dbg_start_v1(ptr)\n\
             declare void @__atto_dbg_fire_v1(i32, ptr, i32, ptr)\n\
             @__atto_dbg_top = internal thread_local global ptr null\n\
             @__atto_dbg_armed = internal global [{count} x i8] zeroinitializer\n\
             @__atto_dbg_manifest = internal constant [{len} x i8] c\"{bytes}\"\n\
             @__atto_dbg_image_v1 = constant {{ i32, i32, ptr, ptr, i64 }} {{ i32 1, i32 {sites}, ptr @__atto_dbg_armed, ptr @__atto_dbg_manifest, i64 {len} }}\n",
            len = manifest.len(), sites = self.sites.len())
    }
}
