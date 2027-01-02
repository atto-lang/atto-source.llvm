// AOT lowering for a closed, scalar Atto subset: checked typed frontend -> LLVM IR.
// Unsupported guest constructs are explicit errors, never silently stubbed.
use std::fmt::Write as _;
use std::io::{Read as IoRead, Write as IoWrite};
use std::process::{Command, Stdio};

mod actor_init;
mod target_native;
#[cfg(atto_nominal_graph)]
mod nominal_llvm_ir;
#[cfg(atto_nominal_graph)]
use atto_nominal_source as nominal_frontend;
#[cfg(atto_nominal_graph)]
mod nominal_native;
#[cfg(atto_nominal_graph)]
#[path = "nominal_http_descriptor.rs"]
mod http_actor_native;
mod portable_diagnostics_v1;
mod launcher_check;
mod namespace_provider;
/// Experimental compiler metadata identity, not resolver or cache authority.
pub mod incremental_declaration_id;
mod owned_unwind;
mod effect_check;
mod native_readonly;
// Experimental host-only native object cache; not enabled by the CLI.
#[cfg(all(target_os = "linux", target_arch = "x86_64"))]
pub mod incremental_objects;
mod sequence_index_guest;
mod bounded_fp64;
mod regex_guest;
mod reactive_int;
mod supervised_actor;
mod event_sourced_native;
mod select_arms_v1;
mod pthreads;
use atto_compiler::reactive_plan;
// Explicit host-side experimental API; no default CLI activation.
pub mod incremental_core;
mod sha256;
mod compiler_cache_key;
mod compiler_artifact_receipt;
#[cfg(all(target_os = "linux", target_arch = "x86_64"))]
mod compiler_artifact_store;
#[cfg(all(target_os = "linux", target_arch = "x86_64"))]
mod compiler_cache_key_policy;
#[cfg(all(target_os = "linux", target_arch = "x86_64"))]
mod compiler_cache_ledger;
mod qualified_provider;
mod debug_probes_v1;
mod qualified_consumer;

use atto_compiler::ast::{BinOp, Type};
use atto_compiler::check::{self, Import, TExpr, TFunc, TProgram, TStmt, TE};

fn scalar_type(t: Type) -> Result<&'static str, String> {
    match t {
        Type::Int => Ok("i64"),
        Type::Bool => Ok("i1"),
        Type::Float => Ok("double"),
        Type::Void => Ok("void"),
        // A generation checked capability, never an address or raw state pointer.
        Type::ActorRef(_) => Ok("i32"),
        _ => Err(format!("E_UNSUPPORTED_NATIVE_TYPE: {}", t.name())),
    }
}

// Recognize only the checked local == literal ? true : ... : false chain.
// No call, mutation, guard or different local can be hidden in this rewrite.
// Absolute residues are injective in an admitted signed span <= 127;
// see atto-source.rs #869, scalar-switch-absolute-mask.smt2.
fn bounded_literal_mask(mut expr: &TE) -> Option<(u32, i64, i64, [u64; 2])> {
    let mut slot = None;
    let mut count = 0usize;
    let mut lo = i64::MAX;
    let mut hi = i64::MIN;
    let mut words = [0u64; 2];
    loop {
        if expr.ty != Type::Bool { return None; }
        match &expr.e {
            TExpr::Bool(false) => break,
            TExpr::Ternary(cond, yes, no) => {
                if count == 64 || cond.ty != Type::Bool || yes.ty != Type::Bool ||
                    !matches!(&yes.e, TExpr::Bool(true)) { return None; }
                let TExpr::Bin(BinOp::Eq, lhs, rhs) = &cond.e else { return None; };
                if lhs.ty != Type::Int || rhs.ty != Type::Int { return None; }
                let (TExpr::Local(id), TExpr::I64(value)) = (&lhs.e, &rhs.e) else { return None; };
                if slot.is_some_and(|prior| prior != *id) { return None; }
                slot = Some(*id);
                count += 1;
                lo = lo.min(*value);
                hi = hi.max(*value);
                let residue = (*value as u64 & 127) as usize;
                words[residue >> 6] |= 1u64 << (residue & 63);
                expr = no;
            }
            _ => return None,
        }
    }
    if count < 8 || (hi as u64).wrapping_sub(lo as u64) >= 128 { return None; }
    Some((slot?, lo, hi, words))
}

struct FunctionEmitter<'a> {
    program: &'a TProgram,
    func: &'a TFunc,
    out: String,
    counter: u32,
    terminated: bool,
    block_name: String,
    slots: Vec<Type>,
    // Explicitly scoped hosted scalar FP64; actor/core/cache profiles unchanged.
    initialized_actor: bool,
    allow_float: bool,
    // Only copied scalar parameters whose slots are never written use incoming SSA.
    direct_params: Vec<bool>,
    stable_symbols: Option<&'a [String]>,
    direct_callees: std::collections::BTreeSet<String>,
    // Innermost scalar loop's (break, continue) targets.
    loop_targets: Vec<(String, String)>,
    // Explicit `--emit-debug-probes` opt-in; false emits zero probe IR.
    emit_debug_probes: bool,
    // Line sites of a probed build; None emits none of their IR.
    debug_image: Option<&'a std::cell::RefCell<debug_probes_v1::Image>>,
    // Only the validated closed portable provider uses status/out returns.
    portable_provider: bool,
}

impl<'a> FunctionEmitter<'a> {
    fn new(program: &'a TProgram, func: &'a TFunc, allow_float: bool) -> Result<Self, String> {
        let mut slots = func.params.clone();
        slots.extend(func.locals.iter().copied());
        if !allow_float && (func.ret == Type::Float || slots.contains(&Type::Float)) {
            return Err("E_UNSUPPORTED_NATIVE_TYPE: float outside hosted scalar profile".into());
        }
        for t in &slots {
            if scalar_type(*t)? == "void" {
                return Err("E_UNSUPPORTED_NATIVE_TYPE: void local".into());
            }
        }
        scalar_type(func.ret)?;
        let mut direct_params: Vec<bool> = func.params.iter()
            .map(|ty| program.actors.is_empty() && matches!(*ty, Type::Int | Type::Bool))
            .collect();
        Self::scan_parameter_writes(&func.body, &mut direct_params);
        Ok(Self {
            program, func, out: String::new(), counter: 0,
            initialized_actor: false, terminated: false, block_name: String::new(), slots, allow_float, direct_params, stable_symbols: None, direct_callees: Default::default(),
            loop_targets: Vec::new(),
            emit_debug_probes: false,
            debug_image: None,
            portable_provider: false,
        })
    }

    /// An actor's code is only in its own functions, named `Actor.function`,
    /// and no other function can have such a name.
    fn in_actor(&self) -> bool {
        self.func.name.split_once('.')
            .is_some_and(|(owner, _)| self.program.actors.iter().any(|a| a.name == owner))
    }

    // Audit every statement in lexical/branch bodies. Unknown IR is
    // conservatively memory-backed; the existing emitter still rejects it.
    fn scan_parameter_writes(body: &[TStmt], direct: &mut [bool]) {
        for stmt in body {
            match stmt {
                TStmt::Set(slot, _) => {
                    if let Some(value) = direct.get_mut(*slot as usize) {
                        *value = false;
                    }
                }
                TStmt::Block(nested) => Self::scan_parameter_writes(nested, direct),
                TStmt::Loop { body, update, .. } => {
                    Self::scan_parameter_writes(body, direct);
                    Self::scan_parameter_writes(update, direct);
                }
                TStmt::Break | TStmt::Continue | TStmt::DebugSite { .. } => {}
                TStmt::If(arms, fallback) => {
                    for (_, nested) in arms {
                        Self::scan_parameter_writes(nested, direct);
                    }
                    if let Some(nested) = fallback {
                        Self::scan_parameter_writes(nested, direct);
                    }
                }
                TStmt::GlobalSet(_, _) | TStmt::Expr(_) | TStmt::Return(_) => {}
                _ => direct.fill(false),
            }
        }
    }

    fn symbol(&self, index: usize) -> Result<String, String> {
        match self.stable_symbols {
            Some(symbols) => symbols.get(index).cloned().ok_or("E_INCREMENTAL_OBJECT: missing checked symbol".into()),
            None => Ok(format!("atto_func_{index}")),
        }
    }

    fn id(&mut self, prefix: &str) -> String {
        self.counter += 1;
        format!("{prefix}{}", self.counter)
    }

    fn instr(&mut self, instruction: impl AsRef<str>) {
        let _ = writeln!(self.out, "  {}", instruction.as_ref());
    }

    fn label(&mut self, name: &str) {
        let _ = writeln!(self.out, "{name}:");
        self.block_name = name.to_string();
        self.terminated = false;
    }

    fn branch(&mut self, name: &str) {
        self.instr(format!("br label %{name}"));
        self.terminated = true;
    }

    fn checked_math(&mut self, opcode: &str, left: &str, right: &str) -> String {
        let pair = self.id("v");
        let overflow = self.id("v");
        let trap = self.id("trap");
        let okay = self.id("okay");
        let result = self.id("v");
        self.instr(format!("%{pair} = call {{ i64, i1 }} @llvm.{opcode}.with.overflow.i64(i64 {left}, i64 {right})"));
        self.instr(format!("%{overflow} = extractvalue {{ i64, i1 }} %{pair}, 1"));
        self.instr(format!("br i1 %{overflow}, label %{trap}, label %{okay}"));
        self.terminated = true;
        self.label(&trap);
        if self.portable_provider { self.instr("ret i32 1"); }
        else {
            self.instr(if self.initialized_actor { "call void @atto_actor_overflow()" } else { "call void @llvm.trap()" });
            self.instr("unreachable");
        }
        self.terminated = true;
        self.label(&okay);
        self.instr(format!("%{result} = extractvalue {{ i64, i1 }} %{pair}, 0"));
        format!("%{result}")
    }

    fn checked_actor_result(&mut self, result: &str, ty: &str, bad: &str) {
        let is_bad = self.id("actor_fail");
        let rejected = self.id("actor_rejected");
        let admitted = self.id("actor_admitted");
        self.instr(format!("%{is_bad} = icmp eq {ty} {result}, {bad}"));
        self.instr(format!("br i1 %{is_bad}, label %{rejected}, label %{admitted}"));
        self.terminated = true;
        self.label(&rejected);
        self.instr("call void @llvm.trap()");
        self.instr("unreachable");
        self.terminated = true;
        self.label(&admitted);
    }

    fn expr(&mut self, expr: &TE) -> Result<String, String> {
        if expr.ty == Type::Float && !self.allow_float {
            return Err("E_UNSUPPORTED_NATIVE_TYPE: float outside hosted scalar profile".into());
        }
        match &expr.e {
            TExpr::I64(n) => Ok(n.to_string()),
            // Exact binary64 literal encoding, including signed zero and subnormals.
            TExpr::F64(n) => Ok(format!("0x{:016X}", n.to_bits())),
            TExpr::FNeg(value) => {
                let x = self.expr(value)?;
                let tmp = self.id("v");
                self.instr(format!("%{tmp} = fneg double {x}"));
                Ok(format!("%{tmp}"))
            }
            TExpr::IntToFloat(value) => {
                let x = self.expr(value)?;
                let tmp = self.id("v");
                self.instr(format!("%{tmp} = sitofp i64 {x} to double"));
                Ok(format!("%{tmp}"))
            }
            TExpr::Bool(b) => Ok(if *b { "true" } else { "false" }.to_string()),
            TExpr::Local(slot) => {
                let idx = *slot as usize;
                let ty = scalar_type(*self.slots.get(idx).ok_or("E_INTERNAL: bad local slot")?)?;
                if self.direct_params.get(idx) == Some(&true) {
                    return Ok(format!("%arg{idx}"));
                }
                let tmp = self.id("v");
                self.instr(format!("%{tmp} = load {ty}, ptr %local{idx}"));
                Ok(format!("%{tmp}"))
            }
            TExpr::Neg(value) => {
                if value.ty != Type::Int {
                    return Err("E_UNSUPPORTED_NATIVE_NEG: expected int".into());
                }
                let x = self.expr(value)?;
                Ok(self.checked_math("ssub", "0", &x))
            }
            TExpr::Not(value) => {
                if value.ty != Type::Bool {
                    return Err("E_UNSUPPORTED_NATIVE_NOT: expected bool".into());
                }
                let x = self.expr(value)?;
                let tmp = self.id("v");
                self.instr(format!("%{tmp} = xor i1 {x}, true"));
                Ok(format!("%{tmp}"))
            }
            TExpr::Bin(op, lhs, rhs) => {
                let a = self.expr(lhs)?;
                let b = self.expr(rhs)?;
                let ty = scalar_type(lhs.ty)?;
                if ty == "double" {
                    // No fast-math or contraction flags: retain IEEE ordered comparisons,
                    // with unordered not-equal matching the existing Wasm scalar semantics.
                    let operation = match op {
                        BinOp::Add => "fadd", BinOp::Sub => "fsub", BinOp::Mul => "fmul",
                        BinOp::Div => "fdiv",
                        BinOp::Eq => "fcmp oeq", BinOp::Ne => "fcmp une",
                        BinOp::Lt => "fcmp olt", BinOp::Le => "fcmp ole",
                        BinOp::Gt => "fcmp ogt", BinOp::Ge => "fcmp oge",
                        _ => return Err("E_UNSUPPORTED_NATIVE_FLOAT_OP: only add/sub/mul/div and comparisons".into()),
                    };
                    let tmp = self.id("v");
                    self.instr(format!("%{tmp} = {operation} double {a}, {b}"));
                    return Ok(format!("%{tmp}"));
                }
                match op {
                    BinOp::Add | BinOp::Sub | BinOp::Mul => {
                        if ty != "i64" {
                            return Err("E_UNSUPPORTED_NATIVE_ARITH: expected int".into());
                        }
                        let op_name = match op {
                            BinOp::Add => "sadd",
                            BinOp::Sub => "ssub",
                            _ => "smul",
                        };
                        Ok(self.checked_math(op_name, &a, &b))
                    }
                    BinOp::Div => Err("E_UNSUPPORTED_NATIVE_DIV: '/' is a float operation".into()),
                    BinOp::DivTrunc => {
                        if ty != "i64" {
                            return Err("E_UNSUPPORTED_NATIVE_DIV: expected int".into());
                        }
                        // Defence in depth: an invalid divisor must never
                        // reach LLVM sdiv, whose overflow is undefined.
                        let zero = self.id("v");
                        let min = self.id("v");
                        let minus_one = self.id("v");
                        let overflow = self.id("v");
                        let bad = self.id("v");
                        let trap = self.id("trap");
                        let okay = self.id("okay");
                        let result = self.id("v");
                        self.instr(format!("%{zero} = icmp eq i64 {b}, 0"));
                        self.instr(format!("%{min} = icmp eq i64 {a}, -9223372036854775808"));
                        self.instr(format!("%{minus_one} = icmp eq i64 {b}, -1"));
                        self.instr(format!("%{overflow} = and i1 %{min}, %{minus_one}"));
                        self.instr(format!("%{bad} = or i1 %{zero}, %{overflow}"));
                        self.instr(format!("br i1 %{bad}, label %{trap}, label %{okay}"));
                        self.terminated = true;
                        self.label(&trap);
                        if self.portable_provider {
                            let status = self.id("division_status");
                            self.instr(format!("%{status} = select i1 %{zero}, i32 2, i32 1"));
                            self.instr(format!("ret i32 %{status}"));
                        } else { self.instr("call void @llvm.trap()"); self.instr("unreachable"); }
                        self.terminated = true;
                        self.label(&okay);
                        self.instr(format!("%{result} = sdiv i64 {a}, {b}"));
                        Ok(format!("%{result}"))
                    }
                    BinOp::And | BinOp::Or => {
                        if ty != "i1" {
                            return Err("E_UNSUPPORTED_NATIVE_LOGICAL: expected bool".into());
                        }
                        let tmp = self.id("v");
                        let opcode = if *op == BinOp::And { "and" } else { "or" };
                        self.instr(format!("%{tmp} = {opcode} i1 {a}, {b}"));
                        Ok(format!("%{tmp}"))
                    }
                    BinOp::Eq | BinOp::Ne | BinOp::Lt | BinOp::Le | BinOp::Gt | BinOp::Ge => {
                        let pred = match op {
                            BinOp::Eq => "eq", BinOp::Ne => "ne",
                            BinOp::Lt => "slt", BinOp::Le => "sle",
                            BinOp::Gt => "sgt", _ => "sge",
                        };
                        let tmp = self.id("v");
                        self.instr(format!("%{tmp} = icmp {pred} {ty} {a}, {b}"));
                        Ok(format!("%{tmp}"))
                    }
                }
            }
            TExpr::Call(index, args) => {
                let fun = self.program.funcs.get(*index as usize)
                    .ok_or("E_INTERNAL: bad function index")?;
                if args.len() != fun.params.len() {
                    return Err("E_INTERNAL: checked call arity mismatch".into());
                }
                let mut pieces = Vec::new();
                for (arg, pty) in args.iter().zip(fun.params.iter()) {
                    let v = self.expr(arg)?;
                    let ty = scalar_type(*pty)?;
                    pieces.push(format!("{ty} {v}"));
                }
                let rty = scalar_type(fun.ret)?;
                let symbol = self.symbol(*index as usize)?;
                if self.stable_symbols.is_some() { self.direct_callees.insert(symbol.clone()); }
                if rty == "void" {
                    self.instr(format!("call void @{symbol}({})", pieces.join(", ")));
                    Ok(String::new())
                } else {
                    let tmp = self.id("v");
                    self.instr(format!("%{tmp} = call {rty} @{symbol}({})", pieces.join(", ")));
                    Ok(format!("%{tmp}"))
                }
            }
            // The runtime refuses a spawn or send once `main` has finished, even
            // from a turn that is still running, so these would depend on timing.
            TExpr::Spawn(..) | TExpr::Send { .. } if self.in_actor() => {
                Err("E_UNSUPPORTED_NATIVE_ACTOR: an actor that starts actors or sends messages".into())
            }
            TExpr::Spawn(actor_type, _) => {
                if self.program.actors.is_empty() {
                    return Err("E_UNSUPPORTED_NATIVE_ACTOR: no actor table".into());
                }
                let result = self.id("actor_ref");
                self.instr(format!("%{result} = call i32 @atto_actor_spawn(i32 {actor_type})"));
                self.checked_actor_result(&format!("%{result}"), "i32", "0");
                Ok(format!("%{result}"))
            }
            TExpr::Send { target, value, .. } => {
                let target_ref = self.expr(target)?;
                let payload = self.expr(value)?;
                let promoted = match value.ty {
                    Type::Int => payload,
                    Type::Bool => {
                        let widened = self.id("mail_bool");
                        self.instr(format!("%{widened} = zext i1 {payload} to i64"));
                        format!("%{widened}")
                    }
                    _ => return Err("E_UNSUPPORTED_NATIVE_MAIL: only int/bool".into()),
                };
                let status = self.id("send_status");
                self.instr(format!(
                    "%{status} = call i32 @atto_actor_send(i32 {target_ref}, i64 {promoted})"
                ));
                self.checked_actor_result(&format!("%{status}"), "i32", "-1");
                // A full mailbox (-2) also fails closed; no silently lost mail.
                let full = self.id("send_full");
                let trapped = self.id("send_trap");
                let accepted = self.id("send_ok");
                self.instr(format!("%{full} = icmp ne i32 %{status}, 0"));
                self.instr(format!("br i1 %{full}, label %{trapped}, label %{accepted}"));
                self.terminated = true;
                self.label(&trapped);
                self.instr("call void @llvm.trap()");
                self.instr("unreachable");
                self.terminated = true;
                self.label(&accepted);
                Ok(String::new())
            }
            TExpr::GlobalGet(slot) => {
                let typ = *self.program.globals.get(*slot as usize)
                    .ok_or("E_INTERNAL: actor state slot outside typed layout")?;
                let raw = self.id("state");
                self.instr(format!("%{raw} = call i64 @atto_actor_state_load(i32 {slot})"));
                match typ {
                    Type::Int => Ok(format!("%{raw}")),
                    Type::Bool => {
                        let boolean = self.id("state_bool");
                        self.instr(format!("%{boolean} = icmp ne i64 %{raw}, 0"));
                        Ok(format!("%{boolean}"))
                    }
                    _ => Err("E_UNSUPPORTED_NATIVE_STATE: only int/bool fields".into()),
                }
            }
            TExpr::Print { value, newline } => {
                if self.program.actors.is_empty() {
                    return Err("E_UNSUPPORTED_NATIVE_PRINT: requires actor bootstrap".into());
                }
                let v = self.expr(value)?;
                let as_int = match value.ty {
                    Type::Int => v,
                    Type::Bool => {
                        let tmp = self.id("print_bool");
                        self.instr(format!("%{tmp} = zext i1 {v} to i64"));
                        format!("%{tmp}")
                    }
                    _ => return Err("E_UNSUPPORTED_NATIVE_PRINT: only int/bool".into()),
                };
                self.instr(format!(
                    "call void @atto_actor_print_i64(i64 {as_int}, i32 {})",
                    i32::from(*newline)
                ));
                Ok(String::new())
            }
            TExpr::InlineTask { body, value } => {
                self.instr("; InlineTaskEnter (caller TaskId, no dispatch)");
                self.block(body)?;
                let result = if let Some(value) = value {
                    self.expr(value)?
                } else {
                    String::new()
                };
                self.instr("; InlineTaskExit");
                Ok(result)
            }
            TExpr::Ternary(cond, yes, no) => {
                if let Some((slot, lo, hi, words)) = bounded_literal_mask(expr) {
                    if self.slots.get(slot as usize) == Some(&Type::Int) {
                        let x = self.expr(&TE { e: TExpr::Local(slot), ty: Type::Int })?;
                        let lower = self.id("mask_lower");
                        let upper = self.id("mask_upper");
                        let range = self.id("mask_range");
                        let select_bit = self.id("mask_select_bit");
                        let select_low = self.id("mask_select_low");
                        let word = self.id("mask_word");
                        let shift = self.id("mask_shift");
                        let shifted = self.id("mask_shifted");
                        let bit = self.id("mask_bit");
                        let hit = self.id("mask_hit");
                        let result = self.id("mask_result");
                        self.instr(format!("%{lower} = icmp sge i64 {x}, {lo}"));
                        self.instr(format!("%{upper} = icmp sle i64 {x}, {hi}"));
                        self.instr(format!("%{range} = and i1 %{lower}, %{upper}"));
                        self.instr(format!("%{select_bit} = and i64 {x}, 64"));
                        self.instr(format!("%{select_low} = icmp eq i64 %{select_bit}, 0"));
                        self.instr(format!("%{word} = select i1 %{select_low}, i64 {}, i64 {}", words[0] as i64, words[1] as i64));
                        self.instr(format!("%{shift} = and i64 {x}, 63"));
                        self.instr(format!("%{shifted} = lshr i64 %{word}, %{shift}"));
                        self.instr(format!("%{bit} = and i64 %{shifted}, 1"));
                        self.instr(format!("%{hit} = icmp eq i64 %{bit}, 1"));
                        self.instr(format!("%{result} = and i1 %{range}, %{hit}"));
                        return Ok(format!("%{result}"));
                    }
                }
                let cv = self.expr(cond)?;
                let yes_label = self.id("tern_yes");
                let no_label = self.id("tern_no");
                let done_label = self.id("tern_end");
                self.instr(format!("br i1 {cv}, label %{yes_label}, label %{no_label}"));
                self.terminated = true;
                self.label(&yes_label);
                let y = self.expr(yes)?;
                let y_pred = self.block_name.clone();
                self.branch(&done_label);
                self.label(&no_label);
                let n = self.expr(no)?;
                let n_pred = self.block_name.clone();
                self.branch(&done_label);
                self.label(&done_label);
                let ty = scalar_type(yes.ty)?;
                if ty == "void" {
                    return Err("E_UNSUPPORTED_NATIVE_TERNARY: void".into());
                }
                let tmp = self.id("v");
                self.instr(format!("%{tmp} = phi {ty} [ {y}, %{y_pred} ], [ {n}, %{n_pred} ]"));
                Ok(format!("%{tmp}"))
            }
            _ => Err(format!("E_UNSUPPORTED_NATIVE_EXPR: {:?}", expr.e)),
        }
    }

    fn leave_debug_frame(&mut self) {
        if self.debug_image.is_some() { self.instr(debug_probes_v1::FRAME_LEAVE); }
    }

    /// One guarded site. The cold path copies the visible scalars out of the
    /// guest's slots, so a debugger reads a copy and cannot write guest state.
    fn debug_site(&mut self, kind: &str, pos: atto_compiler::diag::Pos, visible: &[(String, u32, Type)]) -> Result<(), String> {
        let Some(image) = self.debug_image else { return Ok(()) };
        let visible = &visible[..visible.len().min(debug_probes_v1::MAX_FIELDS)];
        let fields = visible.iter().map(|(name, _, ty)|
            (name.clone(), if *ty == Type::Bool { "bool" } else { "int" })).collect();
        let site = image.borrow_mut().add(kind, &self.func.name, self.func.params.len(), pos.line, fields);
        let (hit, go) = (self.id("dbg_hit"), self.id("dbg_go"));
        for line in debug_probes_v1::site_guard(site, &hit, &go) { self.instr(line); }
        self.terminated = true;
        self.label(&hit);
        for (i, (_, slot, _)) in visible.iter().enumerate() {
            let slot_ty = *self.slots.get(*slot as usize).ok_or("E_INTERNAL: bad debug slot")?;
            let value = self.expr(&TE { e: TExpr::Local(*slot), ty: slot_ty })?;
            let word = if slot_ty == Type::Bool {
                let wide = self.id("dbg_bool");
                self.instr(format!("%{wide} = zext i1 {value} to i64"));
                format!("%{wide}")
            } else { value };
            let at = self.id("dbg_at");
            self.instr(format!("%{at} = getelementptr i64, ptr %dbg_values, i64 {i}"));
            self.instr(format!("store i64 {word}, ptr %{at}"));
        }
        self.instr(debug_probes_v1::fire_call(site, visible.len()));
        self.branch(&go);
        self.label(&go);
        Ok(())
    }

    fn block(&mut self, statements: &[TStmt]) -> Result<(), String> {
        for statement in statements {
            if self.terminated {
                break;
            }
            self.statement(statement)?;
        }
        Ok(())
    }

    fn statement(&mut self, statement: &TStmt) -> Result<(), String> {
        match statement {
            TStmt::Set(slot, value) => {
                let idx = *slot as usize;
                let ty = scalar_type(*self.slots.get(idx).ok_or("E_INTERNAL: bad set slot")?)?;
                if self.direct_params.get(idx) == Some(&true) {
                    return Err("E_INTERNAL: write to incoming SSA-only parameter".into());
                }
                let x = self.expr(value)?;
                self.instr(format!("store {ty} {x}, ptr %local{idx}"));
            }
            TStmt::GlobalSet(slot, value) => {
                let typ = *self.program.globals.get(*slot as usize)
                    .ok_or("E_INTERNAL: actor state index invalid")?;
                let v = self.expr(value)?;
                let as_int = match typ {
                    Type::Int => v,
                    Type::Bool => {
                        let tmp = self.id("store_bool");
                        self.instr(format!("%{tmp} = zext i1 {v} to i64"));
                        format!("%{tmp}")
                    }
                    _ => return Err("E_UNSUPPORTED_NATIVE_STATE: only int/bool".into()),
                };
                self.instr(format!(
                    "call void @atto_actor_state_store(i32 {slot}, i64 {as_int})"
                ));
            }
            TStmt::Expr(expr) => {
                let _ = self.expr(expr)?;
            }
            TStmt::Return(Some(expr)) => {
                let ty = scalar_type(expr.ty)?;
                if ty == "void" {
                    return Err("E_INTERNAL: return void value".into());
                }
                let x = self.expr(expr)?;
                if self.portable_provider {
                    self.instr(format!("store i64 {x}, ptr %portable_out, align 8"));
                    self.instr("ret i32 0");
                } else {
                    self.leave_debug_frame();
                    self.instr(format!("ret {ty} {x}"));
                }
                self.terminated = true;
            }
            TStmt::Return(None) => {
                if self.func.ret != Type::Void {
                    return Err("E_INTERNAL: return without value".into());
                }
                self.leave_debug_frame();
                self.instr("ret void");
                self.terminated = true;
            }
            TStmt::Block(block) => self.block(block)?,
            TStmt::Loop { cond, body, update } => {
                // This scalar CFG is not an actor suspension or scheduling
                // proof. Preserve the existing fail-closed actor boundary.
                if !self.program.actors.is_empty() {
                    return Err("E_UNSUPPORTED_NATIVE_STMT: actor loop requires scheduling lowering".into());
                }
                // The checked frontend currently produces only a simple
                // assignment in the C-style for update. Never let arbitrary
                // control transfers or cleanup execute as an update.
                if update.iter().any(|s| !matches!(s, TStmt::Set(_, _))) {
                    return Err("E_UNSUPPORTED_NATIVE_STMT: non-scalar loop update".into());
                }
                let header = self.id("loop_cond");
                let entry = self.id("loop_body");
                let step = self.id("loop_update");
                let done = self.id("loop_exit");
                self.branch(&header);
                self.label(&header);
                if let Some(test) = cond {
                    if test.ty != Type::Bool {
                        return Err("E_INTERNAL: non-boolean checked loop condition".into());
                    }
                    let cv = self.expr(test)?;
                    self.instr(format!("br i1 {cv}, label %{entry}, label %{done}"));
                    self.terminated = true;
                } else {
                    self.branch(&entry);
                }
                self.label(&entry);
                self.loop_targets.push((done.clone(), step.clone()));
                let result = self.block(body);
                self.loop_targets.pop();
                result?;
                if !self.terminated {
                    self.branch(&step);
                }
                self.label(&step);
                self.block(update)?;
                if !self.terminated {
                    self.branch(&header);
                }
                // An unconditional loop with no break has an unreachable
                // exit. The existing function terminator policy remains.
                self.label(&done);
            }
            TStmt::DebugSite { pos, visible } => self.debug_site("statement", *pos, visible)?,
            TStmt::Break | TStmt::Continue => {
                let (done, step) = self.loop_targets.last()
                    .ok_or("E_INTERNAL: loop transfer outside scalar loop")?;
                let target = if matches!(statement, TStmt::Break) { done } else { step }.clone();
                self.branch(&target);
            }
            // Exhaustive checked match/switch has a defensive impossible
            // fallback. Preserve it as a trap plus a terminator, not naked
            // LLVM unreachable (which would make an unexpected edge UB).
            TStmt::Unreachable => {
                self.instr("call void @llvm.trap()");
                self.instr("unreachable");
                self.terminated = true;
            }
            TStmt::If(arms, fallback) => {
                let end_label = self.id("if_end");
                for (test, body) in arms {
                    let cv = self.expr(test)?;
                    let then_label = self.id("if_then");
                    let next_label = self.id("if_next");
                    self.instr(format!("br i1 {cv}, label %{then_label}, label %{next_label}"));
                    self.terminated = true;
                    self.label(&then_label);
                    self.block(body)?;
                    if !self.terminated {
                        self.branch(&end_label);
                    }
                    self.label(&next_label);
                }
                if let Some(otherwise) = fallback {
                    self.block(otherwise)?;
                }
                if !self.terminated {
                    self.branch(&end_label);
                }
                self.label(&end_label);
            }
            _ => return Err(format!("E_UNSUPPORTED_NATIVE_STMT: {statement:?}")),
        }
        Ok(())
    }

    fn emit(self, index: usize) -> Result<String, String> {
        self.emit_with_callees(index).map(|(body, _)| body)
    }

    fn emit_with_callees(mut self, index: usize) -> Result<(String, std::collections::BTreeSet<String>), String> {
        let return_ty = if self.portable_provider { "i32" } else { scalar_type(self.func.ret)? };
        let mut args = Vec::new();
        for (i, t) in self.func.params.iter().enumerate() {
            args.push(format!("{} %arg{i}", scalar_type(*t)?));
        }
        let symbol = self.symbol(index)?;
        let linkage = if self.portable_provider {
            if !args.is_empty() || self.func.ret != Type::Int || !self.func.locals.is_empty() {
                return Err("E_PORTABLE_PROVIDER: unexpected ABI".into());
            }
            args.extend(["i64 %unused0","i64 %unused1","i64 %unused2","i64 %unused3","ptr %portable_out"].map(str::to_owned));
            ""
        } else if self.stable_symbols.is_some() { "hidden" } else { "internal" };
        let _ = writeln!(self.out, "define {linkage} {return_ty} @{symbol}({}) {{", args.join(", "));
        self.label("entry");
        let all_slots = self.slots.clone();
        for (idx, ty) in all_slots.into_iter().enumerate() {
            if self.direct_params.get(idx) == Some(&true) {
                continue;
            }
            let llty = scalar_type(ty)?;
            self.instr(format!("%local{idx} = alloca {llty}"));
            if idx < self.func.params.len() {
                self.instr(format!("store {llty} %arg{idx}, ptr %local{idx}"));
            } else {
                let zero = match ty { Type::Bool => "false", Type::Float => "0x0000000000000000", _ => "0" };
                self.instr(format!("store {llty} {zero}, ptr %local{idx}"));
            }
        }
        if self.emit_debug_probes {
            self.instr(debug_probes_v1::safepoint_call((index as u32) + 1));
        }
        if let Some(image) = self.debug_image {
            // The frame names its function by its first site, so a function
            // whose statements have no site still appears in the stack.
            let entry_site = image.borrow().next_site();
            for line in debug_probes_v1::frame_enter(entry_site, self.slots.len()) { self.instr(line); }
            let (pos, visible) = debug_probes_v1::first_site(&self.func.body).unwrap_or_default();
            let kind = if self.program.actors.iter().any(|a| a.receive == Some(index as u32)) { "actor_receive" } else { "fn_entry" };
            self.debug_site(kind, pos, visible)?;
        }
        self.block(&self.func.body)?;
        if !self.terminated {
            // The typed checker must prove definite return on reachable paths.
            // An unreachable join block traps rather than inventing a result.
            self.instr("call void @llvm.trap()");
            self.instr("unreachable");
            self.terminated = true;
        }
        let _ = writeln!(self.out, "}}");
        Ok((self.out, self.direct_callees))
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum LibraryProfile {
    Hosted,
    FreestandingCore,
}

// Admission is performed on the *actual compiler tokens*, not on regexes
// over raw source. Comments and literals cannot smuggle imports or produce
// false host-API matches. This scalar-first profile deliberately denies all
// source imports until the typed module resolver enforces layer provenance.
fn admit_freestanding_tokens(
    tokens: &[atto_compiler::lexer::Token],
) -> Result<(), String> {
    use atto_compiler::lexer::Tok;
    for (index, token) in tokens.iter().enumerate() {
        let Tok::Ident(word) = &token.tok else { continue };
        match word.as_str() {
            "import" | "using" => {
                return Err(format!("E_FREESTANDING_FORBIDDEN_IMPORT: {word} is not admitted"));
            }
            "extern" | "foreign" | "ffi" | "syscall" | "dlopen" => {
                return Err(format!("E_FREESTANDING_HOST_EFFECT: {word}"));
            }
            "new" => return Err("E_ALLOCATOR_REQUIRED: 'new' in core-only profile".into()),
            "Array" | "List" | "Map" | "Set" | "Box" | "Arc" | "String" => {
                return Err(format!("E_ALLOCATOR_REQUIRED: heap-backed {word} in core-only profile"));
            }
            "stdio" | "process" | "filesystem" | "socket" | "thread" | "std" |
            "wasi" | "libc" | "java" | "dotnet" | "System" | "net" | "os" => {
                if matches!(tokens.get(index + 1).map(|x| &x.tok),
                            Some(Tok::Dot | Tok::ColonColon)) {
                    return Err(format!("E_FREESTANDING_HOST_EFFECT: {word} qualified host API"));
                }
            }
            _ => {}
        }
    }
    Ok(())
}

/// Core/import borrow boundary for this deliberately scalar-only native
/// compiler slice. No implicit borrow, class ownership, heap handle, stream
/// or generator may cross an imported std.http function signature. Extending
/// this surface to non-Copy types requires a real lifetime-aware borrow proof,
/// not merely adding a type to the LLVM emitter.
fn validate_http_core_copy_boundary(
    library: &atto_compiler::ast::Program,
) -> Result<(), String> {
    use atto_compiler::ast::Type;
    if library.funcs.is_empty() || !library.classes.is_empty()
        || !library.actors.is_empty() || !library.enums.is_empty()
        || library.actor_interface.is_some() || !library.type_names.is_empty()
    {
        return Err("E_NATIVE_IMPORT_BORROW: std.http may expose only closed scalar functions".into());
    }
    for function in &library.funcs {
        if function.is_generator
            || !matches!(function.ret, Type::Int | Type::Bool)
            || function.params.iter().any(|p| !matches!(p.ty, Type::Int | Type::Bool))
        {
            return Err(format!(
                "E_NATIVE_IMPORT_BORROW: non-Copy or effectful core function '{}'",
                function.name
            ));
        }
    }
    Ok(())
}

/// Resolve the *compiler-owned* HTTP scalar library as a separate parsed
/// source unit before type checking. The bootstrap frontend has no general
/// module AST, so this initial native import slice admits only qualified,
/// public free-function calls. Unsupported module imports fail closed; this
/// is not a general filesystem/package importer or a network capability.
fn link_registered_http_import(
    tokens: Vec<atto_compiler::lexer::Token>,
    profile: LibraryProfile,
) -> Result<(Vec<atto_compiler::lexer::Token>, Option<atto_compiler::ast::Program>), String> {
    use atto_compiler::lexer::{Tok, Token};
    use std::collections::BTreeSet;

    let word = |index: usize, expected: &str| {
        matches!(tokens.get(index).map(|t| &t.tok),
            Some(Tok::Ident(name)) if name == expected)
    };
    if !tokens.iter().any(|token| matches!(&token.tok,
        Tok::Ident(name) if name == "import")) {
        return Ok((tokens, None));
    }
    if profile == LibraryProfile::FreestandingCore {
        return Err("E_FREESTANDING_FORBIDDEN_IMPORT: std.http is hosted-only".into());
    }
    // Exactly one, source-leading wildcard alias of the registered identity.
    // The lexer eliminates comments/strings as keyword candidates, and the
    // parser never sees a partial or unvalidated import declaration.
    if !word(0, "import")
        || !matches!(tokens.get(1).map(|t| &t.tok), Some(Tok::Star))
        || !word(2, "as")
        || !word(4, "from")
        || !matches!(tokens.get(6).map(|t| &t.tok), Some(Tok::Semi))
    {
        return Err("E_NATIVE_IMPORT_UNSUPPORTED: expected source-leading import * as alias from \"std.http\";".into());
    }
    let alias = match tokens.get(3).map(|t| &t.tok) {
        Some(Tok::Ident(alias)) if !alias.is_empty()
            && !matches!(alias.as_str(), "import" | "from" | "pub"
                | "define" | "fnc" | "module" | "as") => alias.clone(),
        _ => return Err("E_NATIVE_IMPORT_ALIAS: expected non-keyword namespace alias".into()),
    };
    match tokens.get(5).map(|t| &t.tok) {
        Some(Tok::Str(path)) if path == "std.http" => {}
        Some(Tok::Str(_)) => {
            return Err("E_NATIVE_IMPORT_UNREGISTERED: only registered std.http is admitted".into());
        }
        _ => return Err("E_NATIVE_IMPORT_UNSUPPORTED: import path must be a quoted identity".into()),
    }

    // Compile-time inclusion is NOT the same as concatenating source bytes:
    // the library is independently lexed and parsed into an AST. Its bytes
    // come only from this backend repository's immutable build input, never
    // from working-directory shadow files, env search paths or symlinks.
    const HTTP_SOURCE: &str = include_str!("../stdlib/http/message_policy.atto");
    if HTTP_SOURCE.len() > atto_compiler::SOURCE_CAP {
        return Err("E_NATIVE_IMPORT_LIMIT: packaged library exceeds source cap".into());
    }
    let library_tokens = atto_compiler::lexer::lex(HTTP_SOURCE)
        .map_err(|e| format!("E_NATIVE_IMPORT_LIBRARY_LEX: {e}"))?;
    let library = atto_compiler::parser::Parser::new(library_tokens.clone())
        .parse_program()
        .map_err(|e| format!("E_NATIVE_IMPORT_LIBRARY_PARSE: {e}"))?;
    validate_http_core_copy_boundary(&library)?;
    let library_names: BTreeSet<String> = library.funcs.iter()
        .map(|func| func.name.clone()).collect();
    if library_names.len() != library.funcs.len() || library_names.contains("main") {
        return Err("E_NATIVE_IMPORT_LIBRARY_SHAPE: duplicate or reserved function".into());
    }
    // The current frontend's Func AST does not retain the public modifier.
    // Extract the public surface from the same independently lexed source,
    // at file scope only. A private helper may be linked for internal library
    // calls but never exported to an import alias.
    let mut public_functions = BTreeSet::new();
    let mut depth = 0usize;
    for (i, token) in library_tokens.iter().enumerate() {
        if depth == 0
            && matches!(&token.tok, Tok::Ident(value) if value == "pub")
            && matches!(library_tokens.get(i + 1).map(|t| &t.tok),
                Some(Tok::Ident(value)) if value == "fnc")
        {
            if let Some(Tok::Ident(name)) = library_tokens.get(i + 2).map(|t| &t.tok) {
                if !name.starts_with("http_") || !library_names.contains(name)
                    || !public_functions.insert(name.clone())
                {
                    return Err("E_NATIVE_IMPORT_LIBRARY_EXPORT: invalid public HTTP function".into());
                }
            } else {
                return Err("E_NATIVE_IMPORT_LIBRARY_EXPORT: missing function name".into());
            }
        }
        match &token.tok {
            Tok::LBrace => depth += 1,
            Tok::RBrace => depth = depth.saturating_sub(1),
            _ => {}
        }
    }
    if public_functions.is_empty() {
        return Err("E_NATIVE_IMPORT_LIBRARY_EXPORT: no public HTTP functions".into());
    }

    let mut application_tokens = Vec::with_capacity(tokens.len());
    let mut i = 7;
    while i < tokens.len() {
        if let Tok::Ident(name) = &tokens[i].tok {
            if name == "import" {
                return Err("E_NATIVE_IMPORT_UNSUPPORTED: multiple or nested imports".into());
            }
            // User-authored direct references to the compiler's internal
            // function names cannot bypass the qualified namespace export.
            if library_names.contains(name) {
                return Err(format!("E_NATIVE_IMPORT_PRIVATE: unqualified built-in symbol {name}"));
            }
            if *name == alias {
                if matches!(tokens.get(i + 1).map(|t| &t.tok), Some(Tok::Dot)) {
                    let member = match tokens.get(i + 2).map(|t| &t.tok) {
                        Some(Tok::Ident(member)) => member,
                        _ => return Err("E_NATIVE_IMPORT_MEMBER: expected a public function name".into()),
                    };
                    let qualified = format!("http_{member}");
                    if !public_functions.contains(&qualified) {
                        return Err(format!("E_NATIVE_IMPORT_PRIVATE: no public std.http function {member}"));
                    }
                    if !matches!(tokens.get(i + 3).map(|t| &t.tok), Some(Tok::LParen)) {
                        return Err("E_NATIVE_IMPORT_MEMBER: only qualified calls are supported".into());
                    }
                    application_tokens.push(Token {
                        tok: Tok::Ident(qualified), pos: tokens[i].pos,
                    });
                    i += 3;
                    continue;
                }
                return Err("E_NATIVE_IMPORT_ALIAS: namespace alias cannot be shadowed or used as a value".into());
            }
        }
        application_tokens.push(tokens[i].clone());
        i += 1;
    }
    Ok((application_tokens, Some(library)))
}

/// Closed Spin scalar policy imports. Only three compiler-owned immutable
/// sources are registered. No filesystem lookup, arbitrary package loading,
/// legacy namespace rewrite, or relaxation of the normal typed checker.
fn link_spin_policy_imports(
    tokens: Vec<atto_compiler::lexer::Token>,
    profile: LibraryProfile,
) -> Result<(Vec<atto_compiler::lexer::Token>, Option<atto_compiler::ast::Program>), String> {
    use atto_compiler::lexer::{Tok, Token};
    use std::collections::{BTreeMap, BTreeSet};
    const PREFIX: &str = "atto_spin_policy_v1_";
    fn word(t: &[Token], i: usize, expected: &str) -> bool {
        matches!(t.get(i).map(|x| &x.tok), Some(Tok::Ident(s)) if s == expected)
    }
    fn registered(path: &str) -> Option<(&'static str, &'static str, &'static [&'static str])> {
        match path {
            "atto.core/utf8_width_v1" => Some(("utf8_width_v1", include_str!("../stdlib/core/utf8_width_v1.atto"), &["scalar_width", "is_octet"])),
            "atto.alloc/budget_growth_v2" => Some(("budget_growth_v2", include_str!("../stdlib/core/budget_growth_v2.atto"), &["plan"])),
            "atto.std/html_text_width_v1" => Some(("html_text_width_v1", include_str!("../stdlib/core/html_text_width_v1.atto"), &["octet_width", "checked_step"])),
            _ => None,
        }
    }
    // Preserve historical std.http behavior and its negative controls.
    if !word(&tokens, 0, "import") || !word(&tokens, 1, "module")
        || !matches!(tokens.get(4).map(|t| &t.tok), Some(Tok::Str(p)) if registered(p).is_some()) {
        return link_registered_http_import(tokens, profile);
    }
    if profile != LibraryProfile::Hosted {
        return Err("E_FREESTANDING_FORBIDDEN_IMPORT: Spin policy profile requires hosted compilation".into());
    }
    let mut linked = atto_compiler::ast::Program::default();
    let mut modules: BTreeMap<String, BTreeSet<String>> = BTreeMap::new();
    let mut i = 0usize;
    while word(&tokens, i, "import") {
        if modules.len() >= 3 || !word(&tokens, i+1, "module")
            || !word(&tokens, i+3, "from")
            || !matches!(tokens.get(i+5).map(|t| &t.tok), Some(Tok::Semi)) {
            return Err("E_NATIVE_SPIN_IMPORT: expected bounded leading module imports".into());
        }
        let Some(Tok::Str(path)) = tokens.get(i+4).map(|t| &t.tok) else {
            return Err("E_NATIVE_SPIN_IMPORT: expected registered identity".into());
        };
        let (name, source, exports) = registered(path)
            .ok_or("E_NATIVE_SPIN_IMPORT: unregistered identity")?;
        if !word(&tokens, i+2, name) || modules.contains_key(name) {
            return Err("E_NATIVE_SPIN_IMPORT: wrong or duplicate declared module name".into());
        }
        if source.len() > atto_compiler::SOURCE_CAP {
            return Err("E_NATIVE_SPIN_IMPORT: library exceeds source limit".into());
        }
        let lib = atto_compiler::lexer::lex(source).map_err(|e| e.to_string())?;
        if lib.len() < 7 || !word(&lib, 0, "define") || !word(&lib, 1, "module")
            || !word(&lib, 2, name) || !word(&lib, 3, "as")
            || !word(&lib, lib.len()-2, "end")
            || !matches!(lib.last().map(|t| &t.tok), Some(Tok::Eof)) {
            return Err("E_NATIVE_SPIN_IMPORT: malformed packaged module".into());
        }
        // Only the independently parsed packaged scalar declarations are
        // flattened. The explicitly enumerated exports must be exact.
        let mut body = lib[4..lib.len()-2].to_vec();
        body.push(lib.last().unwrap().clone());
        let original = atto_compiler::parser::Parser::new(body.clone()).parse_program()
            .map_err(|e| e.to_string())?;
        validate_http_core_copy_boundary(&original)?;
        let expected: BTreeSet<String> = exports.iter().map(|x| x.to_string()).collect();
        let actual: BTreeSet<String> = original.funcs.iter().map(|x| x.name.clone()).collect();
        if actual != expected || original.funcs.len() != expected.len() {
            return Err("E_NATIVE_SPIN_IMPORT: packaged export set mismatch".into());
        }
        let mut public = BTreeSet::new();
        let mut depth = 0usize;
        for (j, token) in body.iter().enumerate() {
            if depth == 0 && word(&body,j,"pub") && word(&body,j+1,"fnc") {
                if let Some(Tok::Ident(export)) = body.get(j+2).map(|t| &t.tok) {
                    public.insert(export.clone());
                }
            }
            match &token.tok {
                Tok::LBrace => depth += 1,
                Tok::RBrace => depth = depth.checked_sub(1).ok_or("E_NATIVE_SPIN_IMPORT: unmatched brace")?,
                _ => {}
            }
        }
        if public != expected || depth != 0 {
            return Err("E_NATIVE_SPIN_IMPORT: packaged public exports mismatch".into());
        }
        // The three fixed modules use unqualified internal scalar calls.
        // Rewrite only their known function names; reject any future use as
        // a noncall value or local binder rather than guessing its meaning.
        for j in 0..body.len() {
            let rename = match &body[j].tok {
                Tok::Ident(s) if expected.contains(s) => Some(s.clone()),
                _ => None,
            };
            if let Some(s) = rename {
                if !matches!(body.get(j+1).map(|t| &t.tok), Some(Tok::LParen)) {
                    return Err("E_NATIVE_SPIN_IMPORT: unsupported internal function reference".into());
                }
                body[j].tok = Tok::Ident(format!("{PREFIX}{name}_{s}"));
            }
        }
        let renamed = atto_compiler::parser::Parser::new(body).parse_program()
            .map_err(|e| e.to_string())?;
        validate_http_core_copy_boundary(&renamed)?;
        linked.funcs.extend(renamed.funcs);
        modules.insert(name.to_string(), expected);
        i += 6;
    }
    let mut out = Vec::with_capacity(tokens.len());
    while i < tokens.len() {
        if let Tok::Ident(s) = &tokens[i].tok {
            if s.starts_with(PREFIX) || s == "import" {
                return Err("E_NATIVE_SPIN_IMPORT: reserved internal name or late import".into());
            }
            if let Some(exports) = modules.get(s) {
                let member = match tokens.get(i+2).map(|x| &x.tok) {
                    Some(Tok::Ident(m)) if exports.contains(m) => m,
                    _ => return Err("E_NATIVE_SPIN_IMPORT: unknown public member".into()),
                };
                if !matches!(tokens.get(i+1).map(|x| &x.tok), Some(Tok::Dot))
                    || !matches!(tokens.get(i+3).map(|x| &x.tok), Some(Tok::LParen)) {
                    return Err("E_NATIVE_SPIN_IMPORT: module may only qualify a call".into());
                }
                out.push(Token { tok: Tok::Ident(format!("{PREFIX}{s}_{member}")), pos: tokens[i].pos });
                i += 3;
                continue;
            }
        }
        out.push(tokens[i].clone());
        i += 1;
    }
    Ok((out, Some(linked)))
}

pub fn compile_ir(source: &str) -> Result<String, String> {
    compile_ir_with_profile(source, LibraryProfile::Hosted)
}

fn compile_ir_with_profile(source: &str, profile: LibraryProfile) -> Result<String, String> {
    compile_ir_with_effect_profile(source, profile, None)
}

fn compile_ir_with_effect_profile(
    source: &str, profile: LibraryProfile,
    effect_profile: Option<effect_check::Profile>,
) -> Result<String, String> {
    compile_hosted_ir(source, profile, effect_profile, false)
}

fn compile_hosted_ir(
    source: &str, profile: LibraryProfile,
    effect_profile: Option<effect_check::Profile>, executable: bool,
) -> Result<String, String> {
    if profile == LibraryProfile::Hosted && effect_profile.is_none()
        && source.len() <= atto_compiler::SOURCE_CAP
    {
        if let Some(plan) = atto_compiler::regex_pattern_v1::try_plan(source)
            .map_err(|e| e.to_string())?
        {
            if executable && plan.export() != "main" {
                return Err("E_ENTRY: regex library export requires --emit-llvm or a zero-argument main".into());
            }
            return Ok(regex_guest::emit(&plan));
        }
    }
    compile_ir_impl(source, profile, effect_profile, None)
}

#[cfg(test)]
fn compile_ir_with_debug_probes(
    source: &str, profile: LibraryProfile,
    effect_profile: Option<effect_check::Profile>,
    emit_debug_probes: bool,
) -> Result<String, String> {
    compile_ir_impl_with_probes(source, profile, effect_profile, None, None, emit_debug_probes.then_some("main.atto"))
}

fn compile_ir_impl(
    source: &str, profile: LibraryProfile,
    effect_profile: Option<effect_check::Profile>,
    partitions: Option<&mut Vec<String>>,
) -> Result<String, String> {
    compile_ir_impl_export(source, profile, effect_profile, partitions, None)
}

fn compile_ir_impl_export(
    source: &str, profile: LibraryProfile,
    effect_profile: Option<effect_check::Profile>,
    partitions: Option<&mut Vec<String>>,
    qualified_export: Option<&str>,
) -> Result<String, String> {
    compile_ir_impl_with_probes(source, profile, effect_profile, partitions, qualified_export, None)
}

fn compile_ir_impl_with_probes(
    source: &str, profile: LibraryProfile,
    effect_profile: Option<effect_check::Profile>,
    partitions: Option<&mut Vec<String>>,
    qualified_export: Option<&str>,
    // The source name recorded in a probed build; None emits no probe IR.
    debug_file: Option<&str>,
) -> Result<String, String> {
    let debug_sites = debug_file.is_some() && partitions.is_none() && qualified_export.is_none();
    match admit_ir_impl(source, profile, effect_profile, partitions.is_some(), qualified_export.is_some(), debug_sites)? {
        AdmittedIr::Direct(_) if debug_file.is_some() => Err("E_DEBUG_PROBES_PROFILE: --emit-debug-probes has no hooks yet for programs that use signals, \
            bounded float arrays, sequence indexes or the borrow-default-v1 profile".into()),
        AdmittedIr::Direct(ir) => Ok(ir),
        AdmittedIr::Typed(typed, startup) => {
            let float_allowed = profile == LibraryProfile::Hosted && effect_profile.is_none();
            let entry = match qualified_export {
                Some(export) => NativeEntry::Qualified(export),
                None => NativeEntry::Process,
            };
            emit_admitted_ir(&typed, startup.as_ref(), float_allowed, partitions, entry,
                debug_file.map(|file| debug_probes_v1::Source { file, text: source }))
        }
    }
}

/// Source that passed every frontend and profile gate. `Direct` profiles lower
/// themselves; `Typed` still needs LLVM emission.
enum AdmittedIr {
    Direct(String),
    Typed(atto_compiler::check::TProgram, Option<actor_init::Plan>),
}

/// The single externally visible entry of an emitted module.
#[derive(Clone, Copy)]
enum NativeEntry<'a> {
    Process,
    Qualified(&'a str),
    /// A checked `int` function with this name and arity, exported full width.
    #[allow(dead_code)] // only the linux x86-64 session and tests select it
    Provider(&'a str, usize),
}

/// Names the collection feature behind a parse failure. Used only once parsing
/// has failed, so it never refuses source this compiler can lower, such as a
/// user type called Map. Strings and comments are not tokens and cannot match.
fn unlowered_collection(toks: &[atto_compiler::lexer::Token]) -> Option<&'static str> {
    use atto_compiler::lexer::Tok;
    let word = |i: usize| match toks.get(i).map(|t| &t.tok) { Some(Tok::Ident(w)) => w.as_str(), _ => "" };
    let is = |i: usize, tok: Tok| toks.get(i).is_some_and(|t| t.tok == tok);
    if (0..toks.len()).any(|i| matches!(word(i), "Map" | "Entry") && is(i + 1, Tok::Lt)) {
        return Some("E_UNSUPPORTED_MAP_ENTRY: native Map/Entry ownership, allocation and typed lowering are not implemented");
    }
    if (0..toks.len()).any(|i| word(i) == "Record" && !word(i + 1).is_empty()) {
        return Some("E_UNSUPPORTED_RECORD: native closed Record field typing and mutable slot lowering are not implemented");
    }
    if (0..toks.len()).any(|i| is(i + 1, Tok::LBracket)
        && matches!(toks.get(i + 2).map(|t| &t.tok), Some(Tok::Str(_))) && !word(i).is_empty()) {
        return Some("E_UNSUPPORTED_INDEX_WRITE: string keys need a typed Map or closed Record; a nominal struct has no bracket index");
    }
    None
}

fn admit_ir_impl(
    source: &str, profile: LibraryProfile,
    effect_profile: Option<effect_check::Profile>,
    partitioned: bool, exported: bool, debug_sites: bool,
) -> Result<AdmittedIr, String> {
    if exported && (partitioned || profile != LibraryProfile::FreestandingCore || effect_profile.is_some()) {
        return Err("E_QUALIFIED_PROVIDER: closed core export required".into());
    }
    if partitioned && (profile != LibraryProfile::FreestandingCore || effect_profile.is_some()) {
        return Err("E_INCREMENTAL_OBJECT: closed core profile required".into());
    }
    if source.len() > atto_compiler::SOURCE_CAP {
        return Err("E_SOURCE_LIMIT: native Atto input exceeds 64 KiB".into());
    }
    let toks = reactive_plan::lex_for_dispatch(source).map_err(|e|e.to_string())?;
    if atto_compiler::directed_pipe::unlowered_pos(&toks).is_some() {
        return Err("E_UNSUPPORTED_CONTINUOUS_PIPE: typed source/sink DATA graph needs native guest transport and PipeHandle".into());
    }
    // Native AOT may not reinterpret a protected actor state schema as
    // ordinary fields, even when the scalar target linker would otherwise
    // admit a nested actor declaration.
    let has_attached_actor_state = toks.windows(5).any(|w|
        matches!((&w[0].tok,&w[1].tok,&w[2].tok,&w[3].tok,&w[4].tok),
            (atto_compiler::lexer::Tok::Ident(a),
             atto_compiler::lexer::Tok::Ident(b),
             atto_compiler::lexer::Tok::Ident(c),
             atto_compiler::lexer::Tok::Ident(d),
             atto_compiler::lexer::Tok::Ident(_))
                if a=="define"&&b=="state"&&c=="on"&&d=="actor"));
    if has_attached_actor_state {
        let headers=atto_compiler::target_syntax::parse_target_declarations(&toks)
            .map_err(|d|d.to_string())?;
        if !headers.actor_state_attachments.is_empty() {
            return Err("E_UNSUPPORTED_NATIVE_STATE: actor guarded state lowering, startup and fenced leases are not yet proven".into());
        }
    }
    if profile == LibraryProfile::FreestandingCore {
        admit_freestanding_tokens(&toks)?;
    }
    if reactive_plan::uses_signals(&toks) {
        if profile != LibraryProfile::Hosted || effect_profile.is_some()
            || partitioned || exported
            || source.lines().next() == Some("// atto-ownership: borrow-default-v1") {
            return Err("E_REACTIVE_INT: incompatible compilation profile".into());
        }
        return reactive_int::compile(source).map_err(|e| format!("E_REACTIVE_INT: {e}")).map(AdmittedIr::Direct);
    }
    // The closed hosted sequence profile must never bypass strict effect or
    // freestanding/partition gates. Other source retains the normal path.
    if profile == LibraryProfile::Hosted && effect_profile.is_none() && !partitioned
        && source.lines().next() != Some("// atto-ownership: borrow-default-v1") {
        if let Some(ir) = bounded_fp64::try_lower(&toks)? {
            return Ok(AdmittedIr::Direct(ir));
        }
        if let Some(ir) = sequence_index_guest::try_lower(&toks).map_err(|e| e.to_string())? {
            return Ok(AdmittedIr::Direct(ir));
        }
    }
    let (toks, linked_http) = link_spin_policy_imports(toks, profile)?;
    // The explicit source profile selects a separate closed native proof.
    // Never alter the legacy checker or freestanding/effect admission.
    if source.lines().next() == Some("// atto-ownership: borrow-default-v1") {
        if profile != LibraryProfile::Hosted || effect_profile.is_some() || linked_http.is_some() {
            return Err("E_NATIVE_READONLY: incompatible library/effect profile".into());
        }
        // Parse the original tokens directly; target-link rewrites must not
        // erase declarations before the closed profile's admission proof.
        // Check original parsed declarations; target-link rewrites must not
        // remove unsupported declarations before whole-profile admission.
        let program = atto_compiler::parser::Parser::native_readonly(toks).parse_program()
            .map_err(|e| e.to_string())?;
        native_readonly::admit_source(&program)?;
        let candidate = check::check_native_readonly_candidate(&program).map_err(|e| e.to_string())?;
        return native_readonly::emit(&program, &candidate).map(AdmittedIr::Direct);
    }
    let mut toks = atto_compiler::module_lower::lower(toks).map_err(|e| e.to_string())?;
    let startup = actor_init::lower(&mut toks).map_err(|d| d.to_string())?;
    if startup.is_some() && (profile != LibraryProfile::Hosted || effect_profile.is_some()
        || linked_http.is_some() || partitioned || exported || target_native::requires_target_link(&toks)) {
        return Err("E_INIT_PROFILE: plain hosted actors required".into());
    }
    let mut program = if target_native::requires_target_link(&toks) {
        target_native::lower(&toks)?
    } else if profile == LibraryProfile::FreestandingCore && effect_profile.is_none() {
        let missing = unlowered_collection(&toks);
        atto_compiler::parser::Parser::parse_freestanding_named_literals(toks)
            .map_err(|e| missing.map_or_else(|| e.to_string(), str::to_owned))?
    } else {
        let missing = unlowered_collection(&toks);
        atto_compiler::parser::Parser::new(toks).parse_program()
            .map_err(|e| missing.map_or_else(|| e.to_string(), str::to_owned))?
    };
    let mut linked_names = Vec::new();
    if let Some(library) = linked_http {
        // Merge independently checked source units at the AST boundary, not
        // by text concatenation. The normal typed checker enforces all call
        // signatures and duplicate declaration rules on the linked program.
        linked_names.extend(library.funcs.iter().map(|f| f.name.clone()));
        program.funcs.extend(library.funcs);
    }
    let typed = if debug_sites {
        let mut typed = check::check_with_debug_sites(&program).map_err(|e| e.to_string())?;
        // Linked library bodies have positions in another file, and a spawn helper
        // would add a second function to the line of its `spawn`.
        for func in typed.funcs.iter_mut().filter(|f| linked_names.contains(&f.name) || actor_init::is_spawn_helper(&f.name)) {
            debug_probes_v1::strip_sites(&mut func.body);
        }
        typed
    } else { check::check(&program).map_err(|e|e.to_string())? };
    if let Some(strict) = effect_profile {
        // Full typed tree, before backend IR or any output-file creation.
        // This is a source-effect gate only, never WCET/AOT certification.
        effect_check::admit(&typed, strict)?;
    }
    if profile == LibraryProfile::FreestandingCore {
        if !typed.imports.is_empty() {
            return Err("E_FREESTANDING_FORBIDDEN_IMPORT: typed host imports".into());
        }
        if typed.heap || typed.strings || typed.guest_eh || !typed.data.is_empty() {
            return Err("E_ALLOCATOR_REQUIRED: non-scalar runtime payload in core-only profile".into());
        }
        if !typed.actors.is_empty() || !typed.globals.is_empty() ||
           !typed.generators.is_empty() {
            return Err("E_FREESTANDING_RUNTIME: implicit actor/executor/global runtime".into());
        }
    }
    let native_actor_mode = !typed.actors.is_empty();
    if !typed.generators.is_empty() || typed.heap || typed.strings ||
       typed.guest_eh || !typed.data.is_empty() {
        return Err("E_UNSUPPORTED_NATIVE_RUNTIME: guest object heap/string/generator/exception not lowered".into());
    }
    if typed.actors.len() > 32 || typed.globals.len() > 1024 {
        return Err("E_NATIVE_ACTOR_LIMIT: 32 actors, 1024 state slots".into());
    }
    if !native_actor_mode && (!typed.imports.is_empty() || !typed.globals.is_empty()) {
        return Err("E_UNSUPPORTED_NATIVE_RUNTIME: standalone I/O and actor state require actor runtime".into());
    }
    // This compiler lowers starting values itself, for one shape of actor
    // (src/actor_init.rs). Without this check, other actors would compile
    // to a program that never runs on_start.
    if typed.actors.iter().any(|a| a.start.is_some()) {
        return Err("E_UNSUPPORTED_NATIVE_ACTOR: an actor with on_start outside the integer startup profile".into());
    }
    if typed.imports.contains(&Import::ActorSendResult) {
        return Err("E_UNSUPPORTED_NATIVE_ACTOR: a program that uses what send returns".into());
    }
    for import in &typed.imports {
        if !native_actor_mode || !matches!(import,
            Import::ActorSpawn | Import::ActorSend | Import::PrintI64 |
            Import::PrintBool | Import::PrintNewline
        ) {
            return Err(format!("E_UNSUPPORTED_NATIVE_IMPORT: {import:?}"));
        }
    }
    for typ in &typed.globals {
        if !matches!(typ, Type::Int | Type::Bool) {
            return Err("E_UNSUPPORTED_NATIVE_STATE: only int/bool actor slots".into());
        }
    }
    for actor in &typed.actors {
        if actor.receive.is_none() {
            return Err("E_UNSUPPORTED_NATIVE_ACTOR: every actor requires receive".into());
        }
    }
    if startup.is_some() && (typed.actors.len() != 1 || typed.actors[0].inits.len() != 1) {
        return Err("E_INIT_PROFILE: expected one initialized actor and one field".into());
    }
    let main = typed.funcs.get(typed.main as usize)
        .ok_or("E_INTERNAL: main index not found")?;
    if !main.params.is_empty() || main.ret != Type::Int {
        return Err("E_UNSUPPORTED_NATIVE_MAIN: requires main(): int".into());
    }
    Ok(AdmittedIr::Typed(typed, startup))
}

fn provider_index(typed: &atto_compiler::check::TProgram, symbol: &str, arity: usize) -> Result<usize, String> {
    let (index, provider) = typed.funcs.iter().enumerate().find(|(_, f)| f.name == symbol)
        .ok_or("E_NAMESPACE_SYMBOL: checked provider missing")?;
    if provider.ret != Type::Int || provider.params.len() != arity
        || provider.params.iter().any(|t| *t != Type::Int) {
        return Err("E_NAMESPACE_ARITY: checked provider ABI mismatch".into());
    }
    Ok(index)
}

/// Checks a closed freestanding provider without emitting any IR.
fn admit_provider_source(source: &str, symbol: &str, arity: usize)
    -> Result<atto_compiler::check::TProgram, String> {
    match admit_ir_impl(source, LibraryProfile::FreestandingCore, None, false, true, false)? {
        AdmittedIr::Typed(typed, _) => {
            provider_index(&typed, symbol, arity)?;
            Ok(typed)
        }
        AdmittedIr::Direct(_) => Err("E_NAMESPACE_PROFILE: alternate lowering denied".into()),
    }
}

fn emit_provider_ir(typed: &atto_compiler::check::TProgram, symbol: &str, arity: usize) -> Result<String, String> {
    emit_admitted_ir(typed, None, false, None, NativeEntry::Provider(symbol, arity), None)
}

fn emit_admitted_ir(
    typed: &atto_compiler::check::TProgram, startup: Option<&actor_init::Plan>, float_allowed: bool,
    mut partitions: Option<&mut Vec<String>>,
    entry: NativeEntry<'_>, debug_source: Option<debug_probes_v1::Source<'_>>,
) -> Result<String, String> {
    let emit_debug_probes = debug_source.is_some();
    let native_actor_mode = !typed.actors.is_empty();
    let startup_fn = startup.map(|plan| typed.funcs.iter().position(|f| f.name == plan.start())
        .ok_or("E_INIT_PROFILE: missing startup")).transpose()?;
    let mut out = String::from(
        "; Atto scalar native AOT: checked typed frontend, direct LLVM IR, no guest interpreter\n\
         declare void @llvm.trap()\n\
         declare { i64, i1 } @llvm.sadd.with.overflow.i64(i64, i64)\n\
         declare { i64, i1 } @llvm.ssub.with.overflow.i64(i64, i64)\n\
         declare { i64, i1 } @llvm.smul.with.overflow.i64(i64, i64)\n\n");
    if native_actor_mode {
        out.push_str(
            "; Actor-owned C ABI with pthread per-actor stack/arena: no guest GC.\n\
             declare i32 @atto_actor_spawn(i32)\n\
             declare i32 @atto_actor_send(i32, i64)\n\
             declare i64 @atto_actor_state_load(i32)\n\
             declare void @atto_actor_state_store(i32, i64)\n\
             declare void @atto_actor_print_i64(i64, i32)\n\
             declare void @atto_actor_finish()\n\n"
        );
    }
    // A partition or an exported provider has no process entry to start an
    // agent from, so line sites exist only in whole programs.
    let debug_image = (emit_debug_probes && partitions.is_none() && matches!(entry, NativeEntry::Process))
        .then(|| std::cell::RefCell::new(debug_probes_v1::Image::default()));
    if emit_debug_probes {
        out.push_str(debug_probes_v1::llvm_ir_prelude());
    }
    let core_prelude = if partitions.is_some() { out.clone() } else { String::new() };
    let mut declarations = std::collections::BTreeMap::new();
    let mut symbols = Vec::new();
    if partitions.is_some() {
        if typed.funcs.len() > 128 {
            return Err("E_INCREMENTAL_OBJECT: function count exceeds 128".into());
        }
        let mut seen = std::collections::BTreeSet::new();
        for func in &typed.funcs {
            // Exact UTF-8 bytes, not a lossy sanitization or hash. The typed
            // closed module must supply a unique bounded function name.
            if func.name.is_empty() || func.name.len() > 128 || !seen.insert(func.name.as_str()) {
                return Err("E_INCREMENTAL_OBJECT: duplicate or oversized checked function name".into());
            }
            let mut symbol = String::from("atto_decl_");
            for byte in func.name.bytes() { let _ = write!(symbol, "{byte:02x}"); }
            let args = func.params.iter().map(|t| scalar_type(*t)).collect::<Result<Vec<_>,_>>()?;
            declarations.insert(symbol.clone(),format!("declare hidden {} @{symbol}({})\n",
                scalar_type(func.ret)?, args.join(", ")));
            symbols.push(symbol);
        }
    }
    if startup.is_some() {
        out.push_str("declare void @atto_actor_overflow()\ndeclare i32 @atto_actor_spawn_init(i32, ptr, i32)\ndeclare i64 @atto_actor_input(i32)\n");
    }
    for (idx, func) in typed.funcs.iter().enumerate() {
        if let Some(order)=startup.and_then(|p|p.site(&func.name)) {
            let params=(0..order.len()).map(|i|format!("i64 %arg{i}")).collect::<Vec<_>>().join(", ");
            let _=writeln!(out,"define internal i32 @atto_func_{idx}({params}) {{\nentry:\n  %inputs = alloca i64, i32 {}",order.len());
            for (i,slot) in order.iter().enumerate(){
                let _=writeln!(out,"  %p{i} = getelementptr i64, ptr %inputs, i32 {slot}\n  store i64 %arg{i}, ptr %p{i}");
            }
            let _=writeln!(out,"  %child = call i32 @atto_actor_spawn_init(i32 0, ptr %inputs, i32 {})",order.len());
            out.push_str("  %bad = icmp eq i32 %child, 0\n  br i1 %bad, label %fail, label %ok\nfail:\n  call void @llvm.trap()\n  unreachable\nok:\n  ret i32 %child\n}\n");
            continue;
        }
        let allow_float = float_allowed && partitions.is_none() && !native_actor_mode && matches!(entry, NativeEntry::Process);
        let mut emitter = FunctionEmitter::new(typed, func, allow_float)?;
        emitter.emit_debug_probes = emit_debug_probes;
        emitter.debug_image = debug_image.as_ref();
        emitter.initialized_actor = startup.is_some();
        if partitions.is_some() { emitter.stable_symbols = Some(&symbols); }
        let (body, direct_callees) = emitter.emit_with_callees(idx)?;
        if let Some(parts) = partitions.as_deref_mut() {
            let mut part = core_prelude.clone();
            // The checked call-emission path records every emitted direct
            // function reference, including calls inside arguments/branches.
            // A self-call uses the definition; unrelated declarations cannot
            // affect exact partition bytes. No textual IR scanning.
            for callee in &direct_callees {
                if callee != &symbols[idx] {
                    part.push_str(declarations.get(callee)
                        .ok_or("E_INCREMENTAL_OBJECT: missing direct callee ABI")?);
                }
            }
            parts.push(part + &body);
        }
        out.push_str(&body);
        out.push('\n');
    }
    if native_actor_mode {
        // Each actor receives a fresh instance arena and its state initializers
        // run on its own pthread stack. No static LLVM global stores exist.
        for (idx, actor) in typed.actors.iter().enumerate() {
            if let (Some(plan),Some(start))=(startup,startup_fn) {
                let _=writeln!(out,"define internal void @atto_func_{}() {{\nentry:",typed.funcs.len()+idx);
                let mut args=Vec::new();
                for slot in 0..plan.slots {
                    let _=writeln!(out,"  %v{slot} = call i64 @atto_actor_input(i32 {slot})");
                    args.push(format!("i64 %v{slot}"));
                }
                let _=writeln!(out,"  %initial = call i64 @atto_func_{start}({})",args.join(", "));
                let _=writeln!(out,"  call void @atto_actor_state_store(i32 {}, i64 %initial)\n  ret void\n}}",actor.inits[0].0);
                continue;
            }
            let mut init = TFunc {
                name: format!("$actor_init_{idx}"),
                params: Vec::new(), ret: Type::Void, locals: Vec::new(),
                body: actor.inits.iter().map(|(slot, value)|
                    TStmt::GlobalSet(*slot, value.clone())).collect(),
            };
            init.body.push(TStmt::Return(None));
            out.push_str(&FunctionEmitter::new(typed, &init, false)?
                .emit(typed.funcs.len() + idx)?);
            out.push('\n');
        }
        let _ = writeln!(out, "define void @atto_actor_init(i32 %kind) {{\nentry:");
        // Actor code starts at the bottom of its thread's stack. After a fault the runtime
        // jumped out of the last turn, and its frames are gone without having left the list.
        let empty_frames = if debug_image.is_some() { debug_probes_v1::NO_FRAMES } else { "" };
        out.push_str(empty_frames);
        let _ = writeln!(out, "  switch i32 %kind, label %init_invalid [");
        for ai in 0..typed.actors.len() {
            let _ = writeln!(out, "    i32 {ai}, label %init_{ai}");
        }
        let _ = writeln!(out, "  ]");
        for ai in 0..typed.actors.len() {
            let _ = writeln!(out,
                "init_{ai}:\n  call void @atto_func_{}()\n  ret void",
                typed.funcs.len() + ai
            );
        }
        out.push_str("init_invalid:\n  call void @llvm.trap()\n  unreachable\n}\n");
        out.push_str("define void @atto_actor_receive(i32 %kind, i64 %value, i64 %sequence) {\nentry:\n");
        if emit_debug_probes {
            out.push_str("  %dbg_actor_id = zext i32 %kind to i64\n");
            let _ = writeln!(out, "  {}", debug_probes_v1::actor_enter_call("%dbg_actor_id", "0"));
        }
        out.push_str(empty_frames);
        out.push_str("  switch i32 %kind, label %recv_invalid [\n");
        for ai in 0..typed.actors.len() {
            let _ = writeln!(out, "    i32 {ai}, label %recv_{ai}");
        }
        out.push_str("  ]\n");
        for (ai, actor) in typed.actors.iter().enumerate() {
            let rx_idx = actor.receive
                .ok_or("E_UNSUPPORTED_NATIVE_ACTOR: no receive handler")?;
            let func = typed.funcs.get(rx_idx as usize)
                .ok_or("E_INTERNAL: invalid receive function index")?;
            if func.params != [Type::Int, Type::Int] || func.ret != Type::Void {
                return Err("E_UNSUPPORTED_NATIVE_ACTOR: receive ABI mismatch".into());
            }
            let _ = writeln!(out,
                "recv_{ai}:\n  call void @atto_func_{rx_idx}(i64 %value, i64 %sequence)\n  ret void"
            );
        }
        out.push_str("recv_invalid:\n  call void @llvm.trap()\n  unreachable\n}\n");
    }
    let finish = if native_actor_mode { "  call void @atto_actor_finish()\n" }
        else { "" };
    let wrapper_start = out.len();
    let entry_symbol = if partitions.is_some() {
        symbols.get(typed.main as usize).cloned().ok_or("E_INCREMENTAL_OBJECT: missing entry symbol")?
    } else { format!("atto_func_{}",typed.main) };
    match entry {
        NativeEntry::Provider(symbol, arity) => {
            let index = provider_index(typed, symbol, arity)?;
            let args = (0..arity).map(|i| format!("i64 %p{i}")).collect::<Vec<_>>().join(", ");
            let _ = writeln!(out, "define i64 @atto_namespace_provider({args}) {{\nentry:\n  %answer = call i64 @atto_func_{index}({args})\n  ret i64 %answer\n}}\n");
        }
        NativeEntry::Qualified(export) => {
            let _ = writeln!(out, "define i64 @{export}() {{\nentry:\n  %answer = call i64 @{entry_symbol}()\n  ret i64 %answer\n}}\n");
        }
        NativeEntry::Process => {
            let _ = writeln!(out,
                "define i32 @main() {{\nentry:\n{}  %answer = call i64 @{entry_symbol}()\n{}  %code = trunc i64 %answer to i32\n  ret i32 %code\n}}\n",
                if debug_image.is_some() { debug_probes_v1::START_CALL } else { "" }, finish
            );
        }
    }
    if let (Some(image), Some(source)) = (debug_image, debug_source) {
        out.push_str(&image.into_inner().into_ir(source));
    }
    if let Some(parts) = partitions {
        let mut wrapper = core_prelude;
        wrapper.push_str(declarations.get(&entry_symbol)
            .ok_or("E_INCREMENTAL_OBJECT: missing entry ABI")?);
        wrapper.push_str(&out[wrapper_start..]);
        parts.push(wrapper);
    }
    Ok(out)
}

// Compile outputs are staged in the destination directory and atomically
// published only after a complete IR write / successful clang exit. This
// prevents compiler failures from truncating a previous valid artifact.
// Creating a private temp path with create_new also rejects preexisting
// symlinks rather than following them.
static OUTPUT_SEQUENCE: std::sync::atomic::AtomicU64 =
    std::sync::atomic::AtomicU64::new(0);

struct OutputStage {
    temp: std::path::PathBuf,
    destination: std::path::PathBuf,
}

impl OutputStage {
    fn create(
        source: &std::path::Path,
        destination: &std::path::Path,
    ) -> Result<(Self, std::fs::File), String> {
        if let Ok(output_meta) = std::fs::metadata(destination) {
            let source_meta = std::fs::metadata(source)
                .map_err(|e| format!("E_INPUT: {e}"))?;
            #[cfg(unix)]
            {
                use std::os::unix::fs::MetadataExt;
                if source_meta.dev() == output_meta.dev()
                    && source_meta.ino() == output_meta.ino()
                {
                    return Err("E_OUTPUT_SOURCE: output aliases the input source".into());
                }
            }
            if std::fs::canonicalize(destination).ok()
                == std::fs::canonicalize(source).ok()
            {
                return Err("E_OUTPUT_SOURCE: output aliases the input source".into());
            }
        }
        let parent = destination.parent()
            .filter(|p| !p.as_os_str().is_empty())
            .unwrap_or_else(|| std::path::Path::new("."));
        let name = destination.file_name()
            .ok_or("E_OUTPUT: missing output filename")?
            .to_string_lossy();
        for _ in 0..64 {
            let sequence = OUTPUT_SEQUENCE.fetch_add(
                1, std::sync::atomic::Ordering::Relaxed
            );
            let temp = parent.join(format!(
                ".{name}.atto-stage-{}-{sequence}.tmp",
                std::process::id()
            ));
            match std::fs::OpenOptions::new()
                .write(true).create_new(true).open(&temp)
            {
                Ok(file) => return Ok((
                    Self { temp, destination: destination.to_path_buf() },
                    file
                )),
                Err(err) if err.kind() == std::io::ErrorKind::AlreadyExists => continue,
                Err(err) => return Err(format!("E_OUTPUT: {err}")),
            }
        }
        Err("E_OUTPUT: could not allocate unique staging filename".into())
    }

    fn publish(self) -> Result<(), String> {
        std::fs::rename(&self.temp, &self.destination)
            .map_err(|e| format!("E_OUTPUT_PUBLISH: {e}"))
    }
}

impl Drop for OutputStage {
    fn drop(&mut self) {
        let _ = std::fs::remove_file(&self.temp);
    }
}

// A zero-exit wrapper is not enough to prove clang wrote a valid native
// artifact: validate the admitted Linux/x86-64 ELF output before publication.
fn validate_native_artifact(path: &std::path::Path) -> Result<(), String> {
    let mut file = std::fs::File::open(path)
        .map_err(|e| format!("E_CLANG_ARTIFACT: {e}"))?;
    let mut header = [0u8; 20];
    file.read_exact(&mut header)
        .map_err(|e| format!("E_CLANG_ARTIFACT: incomplete ELF header: {e}"))?;
    if header[..4] != [0x7f, b'E', b'L', b'F']
        || header[4] != 2   // ELFCLASS64
        || header[5] != 1   // little endian
        || header[18..20] != [62, 0]  // EM_X86_64
    {
        return Err("E_CLANG_ARTIFACT: expected Linux x86-64 ELF64 output".into());
    }
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        if file.metadata()
            .map_err(|e| format!("E_CLANG_ARTIFACT: {e}"))?
            .permissions().mode() & 0o111 == 0
        {
            return Err("E_CLANG_ARTIFACT: generated ELF is not executable".into());
        }
    }
    Ok(())
}

/// Runs clang, with `input` as its standard input if it reads the program.
fn run_clang(command: &mut Command, input: Option<&str>) -> Result<(), String> {
    let stdin = if input.is_some() { Stdio::piped() } else { Stdio::null() };
    let mut child = command.stdin(stdin).spawn()
        .map_err(|e|format!("E_CLANG: {e}"))?;
    if let Some(input) = input {
        let written = match child.stdin.take() {
            Some(mut stdin) => stdin.write_all(input.as_bytes()),
            None => Err(std::io::Error::other("clang stdin unavailable")),
        };
        if let Err(err) = written {
            let _ = child.kill();
            let _ = child.wait();
            return Err(format!("E_CLANG_INPUT: {err}"));
        }
    }
    let status = child.wait().map_err(|e|format!("E_CLANG_WAIT: {e}"))?;
    if !status.success() {
        return Err(format!("E_CLANG: compilation failed ({status})"));
    }
    Ok(())
}

fn cli(args: Vec<String>) -> Result<(), String> {
    // Diagnostic-only compiler facts. Never reflect requested lock values as
    // measured capabilities; a separate trusted receipt must bind the binary.
    if args.iter().any(|a| a == "--venv-compiler-facts-v1") {
        if args.len() != 1 { return Err("E_ARGS: --venv-compiler-facts-v1 must be used alone".into()); }
        use std::io::Write as _;
        let mut out = std::io::stdout().lock();
        let result = writeln!(out, "atto-compiler-facts-v1\nbackend=llvm\nversion={}\ncompiler_host_arch={}\ncompiler_host_os={}\noutput_family=llvm-native-aot-subset\nsource_commit=unverified\nartifact_sha256=unverified\nruntime_abi=unverified\nmemory_abi=unverified\nmemory_enforcement=unverified\nguest_aot=unverified\nguest_zero_gc=unverified\ncompiler_execution=not-authorized",
            env!("CARGO_PKG_VERSION"), std::env::consts::ARCH, std::env::consts::OS).and_then(|_| out.flush());
        return result.map_err(|e| e.to_string());
    }

    // Explicit closed consumer bindings supplied by trusted orchestration.
    if args.first().is_some_and(|v| v == "--emit-qualified-consumer-ir-v1") {
        if let [_, src, flag, out, bindings @ ..] = args.as_slice() {
            if flag != "-o" || !src.ends_with(".atto") {
                return Err("E_QUALIFIED_CONSUMER: expected source.atto -o output.ll bindings".into());
            }
            let mut bytes = Vec::new();
            std::fs::File::open(src).map_err(|e|e.to_string())?
                .take(4097).read_to_end(&mut bytes).map_err(|e|e.to_string())?;
            let source = std::str::from_utf8(&bytes).map_err(|_|"E_QUALIFIED_CONSUMER: invalid UTF-8")?;
            let ir = qualified_consumer::compile(source, bindings)?;
            let (stage, mut file) = OutputStage::create(std::path::Path::new(src),std::path::Path::new(out))?;
            file.write_all(ir.as_bytes()).map_err(|e|e.to_string())?;
            file.flush().map_err(|e|e.to_string())?;
            drop(file);
            return stage.publish();
        }
        return Err("E_QUALIFIED_CONSUMER: expected explicit binding arguments".into());
    }

    // Full-width scalar provider over stdin; explicit IR only.
    if args.first().is_some_and(|mode| mode == "--emit-namespace-provider-ir") {
        let (namespace, symbol, arity) = match args.as_slice() {
            [_, namespace, symbol] => (namespace, symbol, 0),
            [_, namespace, symbol, count] => (namespace, symbol, match count.as_str() {
                "0" => 0, "1" => 1, "2" => 2, "3" => 3, "4" => 4,
                _ => return Err("E_NAMESPACE_ARITY: invalid expected arity".into()),
            }),
            _ => return Err("E_NAMESPACE_PROFILE: provider arguments".into()),
        };
        let mut bytes = Vec::new();
        std::io::stdin().lock().take(4097).read_to_end(&mut bytes).map_err(|e| e.to_string())?;
        if bytes.len() > 4096 { return Err("E_NAMESPACE_PROFILE: source budget".into()); }
        let source = std::str::from_utf8(&bytes).map_err(|_| "E_NAMESPACE_PROFILE: invalid UTF-8")?;
        let ir = namespace_provider::compile_arity(source, namespace, symbol, arity)?;
        return std::io::stdout().lock().write_all(ir.as_bytes()).map_err(|e| e.to_string());
    }

    // Restricted trusted-host provider export. Explicit IR only, no executable main.
    if args.first().is_some_and(|v| v == "--emit-qualified-provider-ir-v1" || v == "--emit-portable-provider-ir-v1") {
        if let [_, package, version, namespace, symbol, src, flag, out] = args.as_slice() {
            if flag != "-o" || !src.ends_with(".atto") {
                return Err("E_QUALIFIED_PROVIDER: expected source.atto -o output.ll".into());
            }
            let mut bytes = Vec::new();
            std::fs::File::open(src).map_err(|e|e.to_string())?
                .take(4097).read_to_end(&mut bytes).map_err(|e|e.to_string())?;
            let source = std::str::from_utf8(&bytes).map_err(|_|"E_QUALIFIED_PROVIDER: invalid UTF-8")?;
            let ir = if args[0] == "--emit-portable-provider-ir-v1" {
                qualified_provider::compile_portable(source, package, version, namespace, symbol)?
            } else { qualified_provider::compile(source, package, version, namespace, symbol)? };
            let (stage, mut file) = OutputStage::create(std::path::Path::new(src),std::path::Path::new(out))?;
            file.write_all(ir.as_bytes()).map_err(|e|e.to_string())?;
            file.flush().map_err(|e|e.to_string())?;
            drop(file);
            return stage.publish();
        }
        return Err("E_QUALIFIED_PROVIDER: expected package version namespace symbol source.atto -o output.ll".into());
    }

    #[cfg(atto_nominal_graph)]
    if args.first().is_some_and(|mode| mode == "--emit-borrow-report") {
        if let [_, source, out_flag, output, sha_flag, commit] = args.as_slice() {
            if out_flag == "--out" && sha_flag == "--compiler-git-sha" {
                let report = nominal_frontend::borrow_report_file(
                    std::path::Path::new(source), commit, sha256::hex_digest)?;
                std::fs::File::create_new(output)
                    .and_then(|mut file| file.write_all(report.as_bytes()))
                    .map_err(|error| error.to_string())?;
                return Ok(());
            }
        }
        return Err("--emit-borrow-report SOURCE.atto --out REPORT --compiler-git-sha SHA".into());
    }

    // An event-sourced durable actor as LLVM IR. A host links it and runs it with
    // src/main/cpp/oreslang/runtime/EventSourcedActorV1.hpp.
    if args.first().is_some_and(|mode| mode == "--event-sourced-actor-v1") {
        let [_, src, flag, out] = args.as_slice() else {
            return Err("E_ARGS: --event-sourced-actor-v1 source.atto -o output.ll".into());
        };
        if flag != "-o" || !src.ends_with(".atto") {
            return Err("E_ARGS: --event-sourced-actor-v1 source.atto -o output.ll".into());
        }
        let mut source = String::new();
        std::fs::File::open(src).map_err(|e| format!("E_INPUT: {e}"))?
            .take(65537).read_to_string(&mut source).map_err(|e| format!("E_INPUT: {e}"))?;
        let ir = event_sourced_native::compile(&source)?;
        let (stage, mut file) = OutputStage::create(std::path::Path::new(src), std::path::Path::new(out))?;
        file.write_all(ir.as_bytes()).map_err(|e| format!("E_OUTPUT: {e}"))?;
        file.flush().map_err(|e| format!("E_OUTPUT: {e}"))?;
        drop(file);
        return stage.publish();
    }

    // Native nominal source graph, with explicit independently lowered LLVM IR.
    // The trusted runtime links this IR as an ordinary AOT object.
    #[cfg(atto_nominal_graph)]
    if args.first().is_some_and(|a| a == "--emit-nominal-llvm-v1" || a == "--check-nominal-source-v1") {
        match args.as_slice() {
            [mode, src] if mode == "--check-nominal-source-v1" => {
                nominal_frontend::check_file(std::path::Path::new(src))?;
                return Ok(());
            }
            [mode, src, flag, out, options @ ..] if mode == "--emit-nominal-llvm-v1" && flag == "-o" => {
                let sanitize_address = match options {
                    [] => false,
                    [option] if option == "--sanitize-address" => true,
                    _ => return Err("E_ARGS: unknown nominal LLVM emission option".into()),
                };
                let (program, actors) = nominal_frontend::parse_file_with_actors(std::path::Path::new(src))?;
                let mut ir = if sanitize_address {
                    nominal_native::emit_with_address_sanitizer(&program, true)?
                } else { nominal_native::emit(&program)? };
                if program.uses_durable_calls || !actors.is_empty() {
                    event_sourced_native::add_to_program(&mut ir, &actors)?;
                }
                let (stage, mut file) = OutputStage::create(std::path::Path::new(src), std::path::Path::new(out))?;
                file.write_all(ir.as_bytes()).map_err(|e| format!("E_OUTPUT: {e}"))?;
                file.flush().map_err(|e| format!("E_OUTPUT: {e}"))?;
                drop(file);
                return stage.publish();
            }
            _ => return Err("E_ARGS: --emit-nominal-llvm-v1 source.atto -o output.ll [--sanitize-address] or --check-nominal-source-v1 source.atto".into()),
        }
    }

    // What the code of each actor type is, for `atto deploy changed`.
    #[cfg(atto_nominal_graph)]
    if args.first().is_some_and(|a| a == "--print-actor-code-v1") {
        let [_, src] = args.as_slice() else {
            return Err("E_ARGS: --print-actor-code-v1 source.atto".into());
        };
        let program = nominal_frontend::parse_file(std::path::Path::new(src))?;
        print!("{}", nominal_native::actor_code(&program)?);
        print!("{}", nominal_frontend::actor_messages(&program));
        return Ok(());
    }

    // The same program for atto-debugger (spawns and sends name their statement),
    // atto-coverage and atto-profiler (counters).
    #[cfg(atto_nominal_graph)]
    if let Some((mode, compile)) = args.first().and_then(|a| match a.as_str() {
        "--emit-debug-nominal-object-v1" => Some((a, nominal_native::actor_sites::compile as SiteCompiler)),
        "--emit-coverage-nominal-object-v1" => Some((a, nominal_native::counted::coverage as SiteCompiler)),
        "--emit-profile-nominal-object-v1" => Some((a, nominal_native::counted::calls as SiteCompiler)),
        _ => None,
    }) {
        let (src, unit, map, out) = match args.as_slice() {
            [_, src, unit, map, flag, out] if flag == "-o" => (src, unit, map, out),
            _ => return Err(format!("E_ARGS: {mode} source.atto UNIT new-map.json -o output.o")),
        };
        let path = std::path::Path::new(src);
        let source = nominal_frontend::read_single_file(path)?;
        let (stage, file) = OutputStage::create(path, std::path::Path::new(out))?;
        drop(file);
        let text = compile(&source, unit, &stage.temp)?;
        // Never overwrite: a map belongs to exactly one object.
        std::fs::File::create_new(map)
            .and_then(|mut file| file.write_all(text.as_bytes()))
            .map_err(|e| format!("E_OUTPUT: {map}: {e}"))?;
        return stage.publish();
    }
    #[cfg(atto_nominal_graph)]
    if args.first().is_some_and(|a| a == "--instrument-capabilities") {
        if args.len() != 1 {
            return Err("E_ARGS: --instrument-capabilities".into());
        }
        print!("{}", nominal_native::actor_sites::capabilities());
        return Ok(());
    }

    #[cfg(not(atto_nominal_graph))]
    if args.first().is_some_and(|a| a == "--emit-nominal-llvm-v1" || a == "--check-nominal-source-v1") {
        return Err("E_NOMINAL_BUILD: build atto-llvm using nominal-compiler/Cargo.toml to enable native nominal source graphs".into());
    }

    // Isolated library ABI: explicit IR only, never an executable main.
    if let [src, flag, out, mode] = args.as_slice() {
        if flag == "-o" && (mode == "--owned-unwind-v1" || mode == "--growing-array-host-backed-v1") {
            if !src.ends_with(".atto") { return Err("E_SOURCE: input must have the .atto extension".into()); }
            let content = std::fs::read_to_string(src).map_err(|e|format!("E_INPUT: {e}"))?;
            let ir = if mode == "--growing-array-host-backed-v1" {
                if content.len()>65536 || content.starts_with('\u{feff}') || content.contains('\0') {return Err("E_SEQUENCE_SOURCE".into());}
                let tokens=atto_compiler::lexer::lex(&content).map_err(|d|d.to_string())?;
                sequence_index_guest::lower_growing_host(&tokens).map_err(|d|d.to_string())?
            } else {owned_unwind::compile(&content)?};
            let (staged, mut file) = OutputStage::create(std::path::Path::new(src),std::path::Path::new(out))?;
            file.write_all(ir.as_bytes()).map_err(|e|format!("E_OUTPUT: {e}"))?;
            file.flush().map_err(|e|format!("E_OUTPUT: {e}"))?;
            drop(file);return staged.publish();
        }
    }
    let (src, out, options) = match args.as_slice() {
        [src, flag, out, options @ ..] if flag == "-o" =>
            (src, out, options),
        _ => return Err(
            "usage: atto-llvm input.atto -o output [--emit-llvm] [--freestanding-core] [--effect-check=pure|deterministic|no-alloc] [--emit-debug-probes] [--debug-agent=LIBRARY.a] [--select-arms-v1]".into()
        ),
    };
    let mut supervised = false;
    let mut select_arms = false;
    let mut emit_only = false;
    let mut emit_debug_probes = false;
    let mut debug_agent = None;
    let mut profile = LibraryProfile::Hosted;
    let mut effect_profile = None;
    for option in options {
        match option.as_str() {
            "--emit-llvm" if !emit_only => emit_only = true,
            "--supervised-actor-v1" if !supervised => supervised = true,
            "--select-arms-v1" if !select_arms => select_arms = true,
            "--emit-debug-probes" if !emit_debug_probes => emit_debug_probes = true,
            "--freestanding-core" if profile == LibraryProfile::Hosted =>
                profile = LibraryProfile::FreestandingCore,
            x if x.starts_with("--debug-agent=") && debug_agent.is_none() =>
                debug_agent = Some(std::path::PathBuf::from(&x["--debug-agent=".len()..])),
            x if x.starts_with("--effect-check=") && effect_profile.is_none() => {
                effect_profile = Some(effect_check::Profile::from_flag(
                    &x["--effect-check=".len()..]
                ).ok_or("E_EFFECT_PROFILE: unknown strict profile")?);
            }
            _ => return Err(format!("E_ARGS: unknown or repeated option {option}")),
        }
    }
    if profile == LibraryProfile::FreestandingCore && !emit_only {
        return Err("E_ARGS: --freestanding-core requires --emit-llvm".into());
    }
    if let Some(agent) = &debug_agent {
        if !emit_debug_probes || emit_only {
            return Err("E_ARGS: --debug-agent needs --emit-debug-probes and an executable output".into());
        }
        if !agent.is_file() {
            return Err(format!("E_DEBUG_AGENT: no library at {}", agent.display()));
        }
    }
    if !src.ends_with(".atto") {
        return Err("E_SOURCE: input must have the .atto extension".into());
    }
    if supervised && select_arms {
        return Err("E_ARGS: --select-arms-v1 cannot be combined with supervised actors".into());
    }
    if emit_debug_probes && select_arms {
        // That pass rewrites the program, so lines and source hash would not be the user's.
        return Err("E_ARGS: --emit-debug-probes cannot be combined with --select-arms-v1".into());
    }
    let ir = if supervised {
        if profile != LibraryProfile::Hosted || effect_profile.is_some() {
            return Err("E_ARGS: supervised actors require the hosted profile without effect flags".into());
        }
        if emit_debug_probes {
            return Err("E_ARGS: --emit-debug-probes has no hooks in the supervised actor profile".into());
        }
        let mut content = String::new();
        std::fs::File::open(src).map_err(|e| format!("E_INPUT: {e}"))?
            .take(65537).read_to_string(&mut content).map_err(|e| format!("E_INPUT: {e}"))?;
        supervised_actor::compile(&content)?
    } else {
        let mut content = std::fs::read_to_string(src).map_err(|e|format!("E_INPUT: {e}"))?;
        if select_arms {
            content = select_arms_v1::lower(&content)?;
        }
        if emit_debug_probes {
            // Probe safepoints instrument ordinary functions; the specialized
            // regex lane has none, so probed builds use the general emitter.
            compile_ir_impl_with_probes(&content, profile, effect_profile, None, None, Some(src))?
        } else {
            compile_hosted_ir(&content, profile, effect_profile, !emit_only)?
        }
    };
    let (staged, mut stage_file) = OutputStage::create(
        std::path::Path::new(src), std::path::Path::new(out)
    )?;
    if emit_only {
        stage_file.write_all(ir.as_bytes()).map_err(|e|format!("E_OUTPUT: {e}"))?;
        stage_file.flush().map_err(|e|format!("E_OUTPUT: {e}"))?;
        drop(stage_file);
        return staged.publish();
    }
    drop(stage_file);
    // LLVM's clang lowers IR to closed-world machine code in a private staging
    // path; even compiler failure cannot damage the previous output artifact.
    // No Wasm runtime, guest interpreter, dynamic language VM, or collector.
    let native_actor_mode = ir.contains("define void @atto_actor_init(i32 %kind)");
    let reactive = ir.lines().any(|line| line == "define i64 @atto_guest(ptr %g) {");
    let driver = if reactive { "clang++" } else { "clang" };
    let pthread = native_actor_mode || supervised || emit_debug_probes;
    // The C or C++ sources that are linked with the program.
    let mut runtimes: Vec<Vec<std::ffi::OsString>> = Vec::new();
    let mut libraries: Vec<std::ffi::OsString> = Vec::new();
    if reactive {
        let root = std::path::Path::new(option_env!("ATTO_LLVM_REPO_ROOT").unwrap_or(env!("CARGO_MANIFEST_DIR")));
        runtimes.push(vec!["-x".into(), "c++".into(), "-std=c++17".into(), "-I".into(),
            root.join("src/main/cpp").into(), root.join("runtime/reactive_guest.cpp").into()]);
    }
    if native_actor_mode || supervised {
        let runtime = std::path::Path::new(option_env!("ATTO_LLVM_REPO_ROOT").unwrap_or(env!("CARGO_MANIFEST_DIR")))
            .join(if supervised { "runtime/supervised_actor_v1.c" } else { "runtime/actor_runtime.c" });
        if !runtime.is_file() {
            return Err("E_NATIVE_ACTOR_RUNTIME: native C actor runtime missing".into());
        }
        runtimes.push(vec!["-x".into(), "c".into(), runtime.into()]);
    }
    if emit_debug_probes {
        let probes = std::path::Path::new(env!("CARGO_MANIFEST_DIR"))
            .join("runtime/debug_probes_v1.c");
        if !probes.is_file() {
            return Err("E_DEBUG_PROBES_RUNTIME: native C debug probe runtime missing".into());
        }
        let mut probes = vec!["-x".into(), "c".into(), probes.into()];
        if let Some(agent) = &debug_agent {
            // The agent defines the line-site entry points itself.
            probes.push("-DATTO_DBG_EXTERNAL_AGENT".into());
            libraries.extend([agent.into(), "-ldl".into(), "-lm".into()]);
        }
        runtimes.push(probes);
    }
    let clang = || {
        let mut clang = Command::new(driver);
        clang.arg("-O2");
        if pthread { clang.arg("-pthread"); }
        if supervised { clang.arg("-Wno-override-module"); }
        clang
    };
    if runtimes.is_empty() {
        run_clang(clang().args(["-x", "ir", "-", "-o"]).arg(&staged.temp), Some(&ir))?;
    } else {
        // One object for the program and one for each runtime source, made side
        // by side, then linked in this order. `--pthreads=1` takes the same
        // steps one after another, so the executable is the same.
        let mut objects = Vec::new();
        for _ in 0..=runtimes.len() {
            objects.push(OutputStage::create(std::path::Path::new(src), std::path::Path::new(out))?.0);
        }
        pthreads::map(objects.len(), |index| {
            let mut compiler = clang();
            compiler.arg("-c");
            let input = match index.checked_sub(1) {
                None => { compiler.args(["-x", "ir", "-"]); Some(ir.as_str()) }
                Some(runtime) => { compiler.args(&runtimes[runtime]); None }
            };
            run_clang(compiler.arg("-o").arg(&objects[index].temp), input)
        }).into_iter().collect::<Result<(), _>>()?;
        // The staged names end in `.tmp`, which clang hands to the linker.
        run_clang(clang().args(objects.iter().map(|object| &object.temp))
            .args(libraries).arg("-o").arg(&staged.temp), None)?;
    }
    validate_native_artifact(&staged.temp)?;
    staged.publish()
}

fn main() {
    let mut args = std::env::args_os().skip(1).collect();
    match pthreads::take(&mut args) {
        Ok(threads) => pthreads::set(threads),
        Err(error) => {
            eprintln!("{error}");
            std::process::exit(2);
        }
    }
    let args: Vec<String> = args.into_iter()
        .map(|arg| arg.into_string().expect("arguments are UTF-8")).collect();
    #[cfg(not(target_arch = "wasm32"))]
    if args.first().is_some_and(|a| a == "--machine-v1") {
        use atto_compiler::machine_v1::{compile, Target};
        if let Err(error) = compile(&args, Target::Llvm) {
            eprintln!("{error}");
            std::process::exit(1);
        }
        return;
    }
    if args.first().is_some_and(|a| a == "--diagnostic-format=jsonl") {
        std::process::exit(portable_diagnostics_v1::run(&args));
    }
    #[cfg(atto_nominal_graph)]
    if args.first().is_some_and(|a| a == "--check") && args.get(2).is_some_and(|a| a == "--index") {
        std::process::exit(write_index(&args));
    }
    if args.first().is_some_and(|a| a == "--check" || a == "--permission-check=runtime") {
        std::process::exit(launcher_check::run(&args));
    }
    if let Err(e) = cli(args) {
        eprintln!("{e}");
        std::process::exit(1);
    }
}

/// Writes an object whose statements have a name, and returns its map.
#[cfg(atto_nominal_graph)]
type SiteCompiler = fn(&str, &str, &std::path::Path) -> Result<String, String>;

/// How atto-index asks every compiler for facts (its docs/FACTS_V1.md). Gives 1
/// for a program that is refused, whose file says why, and 2 without a file.
#[cfg(atto_nominal_graph)]
fn write_index(args: &[String]) -> i32 {
    let (path, out, unit, revision) = match args {
        [_, path, _, out, flag, unit] if flag == "--index-unit" => (path, out, unit, None),
        [_, path, _, out, flag, unit, commit, sha]
            if flag == "--index-unit"
                && commit == "--compiler-git-sha"
                && sha.len() == 40
                && sha.bytes().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f')) =>
        {
            (path, out, unit, Some(sha.as_str()))
        }
        _ => {
            eprintln!("E_ARGS: --check SOURCE.atto --index NEW_FILE --index-unit UNIT [--compiler-git-sha SHA]");
            return 2;
        }
    };
    let written = nominal_frontend::index_file(std::path::Path::new(path), unit, revision).and_then(|(facts, why)| {
        std::fs::File::create_new(out)
            .and_then(|mut file| file.write_all(facts.as_bytes()))
            .map_err(|e| format!("E_OUTPUT: {e}"))?;
        Ok(why)
    });
    match written {
        Ok(None) => 0,
        Ok(Some(why)) => {
            eprintln!("{why}");
            1
        }
        Err(why) => {
            eprintln!("{why}");
            2
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn file_local_modules_lower_to_plain_native_functions() {
        for (open, close) in [("as", "end"), ("{", "}")] {
            for name in ["foo", "foo.bar.baz"] {
                let source = format!(
                    "define module {name} {open} fnc one(): int {{ return 1; }}
                       pub fnc add(int n): int {{ if n > 0 {{ return n + one(); }} return 0; }} {close}
                     pub fnc main(): int {{ return {name}.add(41); }}");
                for profile in [LibraryProfile::Hosted, LibraryProfile::FreestandingCore] {
                    let ir = compile_ir_with_profile(&source, profile).unwrap_or_else(|e| panic!("{source}: {e}"));
                    assert_eq!(ir.matches("define internal i64 @atto_func_").count(), 3, "{ir}");
                }
                assert!(compile_ir(&source.replace(".add(41)", ".one()")).unwrap_err().contains("E_PRIVATE"));
            }
        }
    }

    #[test]
    fn only_main_and_its_functions_may_start_and_message_actors() {
        let program = |turn: &str| format!("define actor Child as
              receive(ActorMail<int> mail): void {{ stdio.println(mail.value); return; }}
            end
            define actor Parent as
              fnc help(): int {{ {turn} return 0; }}
              receive(ActorMail<int> mail): void {{ self.help(); return; }}
            end
            fnc start(): int {{ val p = spawn Parent(); p.send(1); return 0; }}
            pub fnc main(): int {{ return start(); }}");
        assert!(compile_ir(&program("")).unwrap().contains("call i32 @atto_actor_send("));
        for turn in ["val c = spawn Child();", "val c = spawn Child(); c.send(1);"] {
            let error = compile_ir(&program(turn)).unwrap_err();
            assert!(error.starts_with("E_UNSUPPORTED_NATIVE_ACTOR: an actor that"), "{error}");
        }
    }

    #[test]
    fn on_start_outside_the_startup_profile_is_refused_not_skipped() {
        let program = |init: &str, take: &str, with: &str| format!("define actor First as
              receive(ActorMail<int> mail): void {{ return; }}
            end
            define actor Worker as
              {init}
              state {{ let int count; }}
              on_start(): void {{ {take} self.handle_state(critical-write |s| -> {{ s.count = 7; }}); return; }}
              receive(ActorMail<int> mail): void {{ stdio.println(self.handle_state(critical-read |s| -> s.count)); return; }}
            end
            pub fnc main(): int {{ val w = spawn Worker(){with}; w.send(1); return 0; }}");
        for source in [program("", "", ""),
            program("init { int seed; }", "const data = self.take_init();", " with { init { seed = 1; } }")] {
            let error = compile_ir(&source).unwrap_err();
            assert!(error.starts_with("E_UNSUPPORTED_NATIVE_ACTOR: an actor with on_start"), "{error}");
        }
    }

    #[test]
    fn a_program_that_uses_what_send_returns_is_refused() {
        let program = |body: &str| format!("define actor Worker as
              receive(ActorMail<int> mail): void {{ return; }}
            end
            pub fnc main(): int {{ val w = spawn Worker(); {body} return 0; }}");
        compile_ir(&program("w.send(1);")).unwrap();
        for body in ["if w.send(1).is_err() then return 1; fi",
            "match w.send(1) over on Ok(a) -> { return a.sequence; } on Err(e) -> { return e.code; } end"] {
            let error = compile_ir(&program(body)).unwrap_err();
            assert!(error.starts_with("E_UNSUPPORTED_NATIVE_ACTOR: a program that uses what send returns"), "{error}");
        }
    }

    #[test]
    fn module_symbols_never_collide() {
        // Every module, dotted or not, keeps its own member of the same name.
        let names = ["A", "A_B", "B", "B_C", "A.B", "A.B_C", "A_B.C", "A.B.C"];
        let modules: String = names.iter().enumerate().map(|(value, name)|
            format!("define module {name} {{ pub fnc f(): int {{ return {value}; }} }} ")).collect();
        for (value, name) in names.iter().enumerate() {
            let ir = compile_ir(&format!("{modules} pub fnc main(): int {{ return {name}.f(); }}")).unwrap();
            assert!(ir.contains(&format!("call i64 @atto_func_{value}(")), "{name}: {ir}");
        }
    }

    #[test]
    fn compiled_http_namespace_imports_real_backend_owned_ast() {
        let source = include_str!("../tests/http_stdlib/namespace_import_canary.atto");
        let ir = compile_ir(source).expect("registered public HTTP namespace must compile");
        assert!(ir.contains("define i32 @main()"), "{ir}");
        // The regular typed backend lowers both imported and caller functions
        // to native LLVM; no interpreter or synthetic hardcoded exit 42.
        assert!(ir.contains("@atto_func_"), "{ir}");
        assert!(ir.contains("llvm.trap"), "{ir}");
    }

    #[test]
    fn imported_core_http_signature_rejects_non_copy_and_generator_abises() {
        use atto_compiler::ast::Type;
        let toks=atto_compiler::lexer::lex(include_str!("../stdlib/http/message_policy.atto"))
            .expect("compiler-owned HTTP library lexes");
        let original=atto_compiler::parser::Parser::new(toks).parse_program()
            .expect("compiler-owned HTTP policy parses");
        validate_http_core_copy_boundary(&original)
            .expect("pure, scalar int/bool ABI is admitted");

        let mut non_copy=original.clone();
        non_copy.funcs[0].ret=Type::Class(0);
        let err=validate_http_core_copy_boundary(&non_copy).unwrap_err();
        assert!(err.contains("E_NATIVE_IMPORT_BORROW"), "{err}");

        let mut borrowed=original.clone();
        borrowed.funcs[0].params[0].ty=Type::Str;
        let err=validate_http_core_copy_boundary(&borrowed).unwrap_err();
        assert!(err.contains("E_NATIVE_IMPORT_BORROW"), "{err}");

        let mut suspended=original.clone();
        suspended.funcs[0].is_generator=true;
        let err=validate_http_core_copy_boundary(&suspended).unwrap_err();
        assert!(err.contains("E_NATIVE_IMPORT_BORROW"), "{err}");

        let mut module_like=original.clone();
        module_like.classes.push(atto_compiler::ast::ClassDecl {
            name: "Forbidden".into(),
            pos: Default::default(),
            public: true,
            fields: vec![],
            ctor: None,
            methods: vec![],
        });
        let err=validate_http_core_copy_boundary(&module_like).unwrap_err();
        assert!(err.contains("E_NATIVE_IMPORT_BORROW"), "{err}");
    }

    #[test]
    fn native_http_import_rejects_unregistered_and_private_symbols() {
        let bad = [
            (r#"import * as http from "std.unregistered"; pub fnc main(): int { return 42; }"#,
             "E_NATIVE_IMPORT_UNREGISTERED"),
            (r#"import * as collections from "ores.core.collections"; pub fnc main(): int { return 42; }"#,
             "E_NATIVE_IMPORT_UNREGISTERED"),
            (r#"import * as http from "std.http"; pub fnc main(): int { return http.private_helper(1); }"#,
             "E_NATIVE_IMPORT_PRIVATE"),
            (r#"import * as http from "std.http"; pub fnc main(): int { if http_status_valid(200) then return 42; fi return 1; }"#,
             "E_NATIVE_IMPORT_PRIVATE"),
            (r#"import * as http from "std.http"; import * as http from "std.http"; pub fnc main(): int { return 42; }"#,
             "E_NATIVE_IMPORT_UNSUPPORTED"),
            (r#"import module http from "std.http"; pub fnc main(): int { return 42; }"#,
             "E_NATIVE_IMPORT_UNSUPPORTED"),
            (r#"import * as http from "std.http"; pub fnc main(): int { val x = http; return 42; }"#,
             "E_NATIVE_IMPORT_ALIAS"),
        ];
        for (source, code) in bad {
            let err = compile_ir(source).expect_err("invalid import must emit NO LLVM IR");
            assert!(err.contains(code), "expected {code}, got: {err}");
        }
    }


    #[test]
    fn spin_registered_policy_source_guests_compile() {
        for source in [
            include_str!("../tests/fixtures/alloc-budget-growth-v2.atto"),
            include_str!("../tests/fixtures/alloc-budget-growth-monotonic-v6.atto"),
            include_str!("../tests/fixtures/html-text-width-v1.atto"),
            include_str!("../tests/fixtures/escape-reserve-composition-v7.atto"),
        ] {
            assert!(compile_ir(source).is_ok(), "{:?}", compile_ir(source).err());
        }
    }

    #[test]
    fn spin_registered_policy_import_boundaries_reject() {
        let prefix = "import module budget_growth_v2 from \"atto.alloc/budget_growth_v2\"; ";
        for body in [
            "pub fnc main(): int { return budget_growth_v2.missing(); }",
            "pub fnc main(): int { return atto_spin_policy_v1_budget_growth_v2_plan(0,0,0,0,0); }",
            "pub fnc main(): int { let int budget_growth_v2 = 0; return 42; }",
            "import module budget_growth_v2 from \"atto.alloc/budget_growth_v2\"; pub fnc main(): int { return 42; }",
            "import module unknown from \"atto.alloc/unknown\"; pub fnc main(): int { return 42; }",
        ] {
            assert!(compile_ir(&format!("{prefix}{body}")).is_err(), "{body}");
        }
        assert!(compile_ir("import module wrong from \"atto.alloc/budget_growth_v2\"; pub fnc main(): int { return 42; }").is_err());
        assert!(compile_ir_with_profile(&format!("{prefix}pub fnc main(): int {{ return 42; }}"), LibraryProfile::FreestandingCore).is_err());
    }

    #[test]
    fn native_http_import_is_not_freestanding_and_not_ambient() {
        let source=r#"import * as http from "std.http"; pub fnc main(): int { return 42; }"#;
        let err=compile_ir_with_profile(source, LibraryProfile::FreestandingCore)
            .expect_err("freestanding scalar core cannot import hosted HTTP");
        assert!(err.contains("E_FREESTANDING_FORBIDDEN_IMPORT"), "{err}");
        let no_import="pub fnc main(): int { if http_status_valid(200) then return 42; fi return 1; }";
        let err=compile_ir(no_import).expect_err("compiler does not provide ambient std symbols");
        assert!(err.contains("E_UNBOUND"), "{err}");
        let comment_only="// import * as http from \"std.http\";\npub fnc main(): int { return 42; }";
        assert!(compile_ir(comment_only).is_ok(), "commented import is not a dependency");
    }
    #[test]
    fn native_pipe_and_rpipe_fail_before_emitting_llvm_ir() {
        for direction in ["pipe", "rpipe"] {
            let source = format!("pub fnc main(): int {{ val x = a {direction} b; return 0; }}");
            let e = compile_ir(&source).unwrap_err();
            assert!(e.contains("E_UNSUPPORTED_CONTINUOUS_PIPE"), "{e}");
            let e = compile_ir_with_profile(&source, LibraryProfile::FreestandingCore).unwrap_err();
            assert!(e.contains("E_UNSUPPORTED_CONTINUOUS_PIPE"), "{e}");
        }
        let ir = compile_ir("// rpipe pipe\npub fnc main(): int { return 42; }").unwrap();
        assert!(ir.contains("ret i64 42"));
    }

    #[test]
    fn native_and_freestanding_compilers_fail_closed_on_canonical_source_bytes() {
        for (name, source) in [
            ("actor-forward", include_str!("../fixtures/pipe-rpipe-v1/actor-forward.atto")),
            ("actor-reverse", include_str!("../fixtures/pipe-rpipe-v1/actor-reverse.atto")),
            ("actor-missing-emits", include_str!("../fixtures/pipe-rpipe-v1/actor-missing-emits.atto")),
            ("actor-wrong-direction", include_str!("../fixtures/pipe-rpipe-v1/actor-wrong-direction.atto")),
            ("mixed-channel-stream-forward", include_str!("../fixtures/pipe-rpipe-v1/mixed-channel-stream-forward.atto")),
            ("mixed-channel-stream-reverse", include_str!("../fixtures/pipe-rpipe-v1/mixed-channel-stream-reverse.atto")),
            ("actor-duplicate-direction", include_str!("../fixtures/pipe-rpipe-v1/actor-duplicate-direction.atto")),
            ("actor-mixed-directions", include_str!("../fixtures/pipe-rpipe-v1/actor-mixed-directions.atto")),
            ("stopped-source", include_str!("../fixtures/pipe-rpipe-v1/stopped-source.atto")),
            ("closed-channel", include_str!("../fixtures/pipe-rpipe-v1/closed-channel.atto")),
            ("stopped-consumer", include_str!("../fixtures/pipe-rpipe-v1/stopped-consumer.atto")),
            ("stopped-actor-sink", include_str!("../fixtures/pipe-rpipe-v1/stopped-actor-sink.atto")),
        ] {
            let standard=compile_ir(source)
                .expect_err("native LLVM IR must not be emitted for unlowered actor pipeline");
            assert!(standard.contains("E_UNSUPPORTED_CONTINUOUS_PIPE"),
                "{name}: {standard}");
            let freestanding=compile_ir_with_profile(source, LibraryProfile::FreestandingCore)
                .expect_err("freestanding cannot instantiate guest actor graphs");
            assert!(freestanding.contains("E_UNSUPPORTED_CONTINUOUS_PIPE"),
                "{name}: {freestanding}");
        }
    }

    #[test]
    fn native_main_is_direct_i64_call() {
        let ir = compile_ir("pub fnc main(): int { return 42; }").unwrap();
        assert!(ir.contains("define i32 @main()"));
        assert!(ir.contains("ret i64 42"));
        assert!(!ir.contains("wasm"));
    }
    #[test]
    fn rejects_unbound_identifiers_without_emitting_ir() {
        let e = compile_ir("pub fnc main(): int { return missing_symbol; }").unwrap_err();
        assert!(e.contains("E_UNBOUND"), "{e}");
    }
    #[test]
    fn retains_checked_overflow_intrinsics() {
        let ir = compile_ir("pub fnc main(): int { return 2 + 3; }").unwrap();
        assert!(ir.contains("llvm.sadd.with.overflow.i64"));
        assert!(ir.contains("llvm.trap"));
    }
    #[test]
    fn rejects_runtime_printing_without_native_abi() {
        assert!(compile_ir("pub fnc main(): int { stdio.println(1); return 42; }").is_err());
    }
    #[test]
    fn freestanding_core_compiles_checked_scalar_without_host_runtime() {
        let ir = compile_ir_with_profile(
            "pub fnc add_one(int x): int { return x + 1; } pub fnc main(): int { return add_one(41); }",
            LibraryProfile::FreestandingCore,
        ).unwrap();
        assert!(ir.contains("define i32 @main()"));
        assert!(ir.contains("llvm.sadd.with.overflow.i64"));
        assert!(!ir.contains("@atto_actor_"));
        assert!(!ir.contains("@malloc"));
    }
    #[test]
    fn freestanding_core_ignores_host_names_in_comments() {
        let source = "// import std; stdio.out; new Array<int>;\npub fnc main(): int { return 42; }";
        assert!(compile_ir_with_profile(source, LibraryProfile::FreestandingCore).is_ok());
    }
    #[test]
    fn freestanding_core_rejects_imports_and_host_dependencies() {
        let samples = [
            ("import module host from \"stdlib/std/file.atto\"; pub fnc main(): int { return 42; }", "E_FREESTANDING_FORBIDDEN_IMPORT"),
            ("pub fnc main(): int { stdio.println(1); return 42; }", "E_FREESTANDING_HOST_EFFECT"),
            ("pub fnc main(): int { process.spawn(\"a\"); return 42; }", "E_FREESTANDING_HOST_EFFECT"),
            ("pub fnc main(): int { val x = Array.of(1); return 42; }", "E_ALLOCATOR_REQUIRED"),
            ("pub fnc main(): int { val x = new Error(\"x\"); return 42; }", "E_ALLOCATOR_REQUIRED"),
        ];
        for (source, code) in samples {
            let err = compile_ir_with_profile(source, LibraryProfile::FreestandingCore).unwrap_err();
            assert!(err.contains(code), "{code} got {err}");
        }
    }
}

#[cfg(test)]
mod attached_actor_state_native_no_ir {
    use super::compile_ir;

    #[test]
    fn parsed_attachment_does_not_lower_to_unprotected_native_state() {
        let source=r#"
            define actor Counter as end
            define state on actor Counter as { let int count: 0; }
        "#;
        let error=compile_ir(source).expect_err("no native IR may be emitted for unverified actor state");
        assert!(error.starts_with("E_UNSUPPORTED_NATIVE_STATE:"),"{error}");
    }

    #[test]
    fn exact_shared_counter_examples_are_not_silently_accepted() {
        let inputs=[
            include_str!("../tests/fixtures/actor-attached-state-v1/inline_counter.atto"),
            include_str!("../tests/fixtures/actor-attached-state-v1/attached_counter.atto"),
            include_str!("../tests/fixtures/actor-attached-state-v1/attached_initialized.atto"),
        ];
        for input in inputs {
            let error=compile_ir(input).expect_err(
                "full guarded Counter actor startup/message lowering is not proven");
            assert!(!error.is_empty());
        }
    }
}

#[cfg(test)]
mod incoming_scalar_ssa_tests {
    use super::compile_ir;

    #[test]
    fn fixed_parameter_has_no_binding_stack_slot() {
        let source = "fnc id(int n): int { return n; } pub fnc main(): int { return id(42); }";
        let ir = compile_ir(source).expect("fixed scalar call");
        assert!(ir.contains("ret i64 %arg0"), "{ir}");
        assert!(!ir.contains("alloca"), "{ir}");
    }

    #[test]
    fn unmodified_legacy_mut_parameter_is_still_ssa() {
        let a = "fnc id(int n): int { return n; } pub fnc main(): int { return id(42); }";
        let b = a.replace("int n", "int mut n");
        assert_eq!(compile_ir(a).unwrap(), compile_ir(&b).unwrap());
    }

    #[test]
    fn conditional_write_retains_slot_and_caller_value() {
        let source = "fnc bump(int mut n): int { if n > 0 then set n <- n + 2; fi return n; } pub fnc main(): int { val int n = 20; return bump(n) + n; }";
        let ir = compile_ir(source).expect("legacy writable copied scalar");
        assert!(ir.contains("%local0 = alloca i64"), "{ir}");
        assert!(ir.contains("store i64 %arg0, ptr %local0"), "{ir}");
        assert!(ir.contains("load i64, ptr %local0"), "{ir}");
    }

    #[test]
    fn fixed_parameter_assignment_still_rejected() {
        let source = "fnc bump(int n): int { set n <- n + 2; return n; } pub fnc main(): int { return bump(40); }";
        assert!(compile_ir(source).is_err());
    }
}

#[cfg(test)]
mod native_readonly_tests {
    use super::*;
    const INIT: &str = "// atto-ownership: borrow-default-v1
define class Parcel as
    pub let int value = 0;
    pub constructor(int x, int y) { self.value=x*10+y; }
end
define class Stamp as pub let int code = 1; end
fnc get(Parcel p): int { return p.value; }
pub fnc main(): int {
    let p=Parcel::new(4,1);
    let s=Stamp::new();
    return get(p)+s.code;
}";

    #[test]
    fn native_parameterized_construction_keeps_factory_identity() {
        let ir = compile_ir(INIT).unwrap();
        assert_eq!(ir, compile_ir(&INIT.replace("Parcel::new", "new Parcel")).unwrap());
        assert!(ir.contains("root_objects=2 root_payload_bytes=16"));
        assert!(ir.contains("call i64 @atto_ro_mul(i64 4, i64 10)"));
        for args in ["()", "(4)", "(true,1)", "(4,1,0)"] {
            assert!(compile_ir(&INIT.replace("(4,1)", args)).is_err());
        }
    }

    #[test]
    fn native_checked_field_defaults_precede_constructor_writes() {
        let source = INIT.replace("value = 0", "value = 98 + 1")
            .replace("code = 1", "code = 3 * 2 - 5");
        let ir = compile_ir(&source).unwrap();
        assert_eq!(ir, compile_ir(&source.replace("Parcel::new", "new Parcel")
            .replace("Stamp::new", "new Stamp")).unwrap());
        let first = ir.find("call i64 @atto_ro_add(i64 98, i64 1)").unwrap();
        assert!(first < ir.find("call i64 @atto_ro_mul(i64 4, i64 10)").unwrap());
        assert!(ir.contains("call i64 @atto_ro_mul(i64 3, i64 2)"));
        for invalid in ["x", "self.value", "get(self)", "true", "3 / 2", "Integer.div_trunc(3, 2)"] {
            assert!(compile_ir(&source.replace("98 + 1", invalid)).is_err(), "{invalid}");
        }
        assert!(compile_ir(&source.replace("let int value", "val int value")).is_err());
    }

    #[test]
    fn native_factory_rechecks_source_permissions_and_arity() {
        use atto_compiler::{ast::FieldMode, lexer, parser::Parser};
        let mut source = Parser::new(lexer::lex(INIT).unwrap()).parse_program().unwrap();
        let candidate = check::check_native_readonly_candidate(&source).unwrap();
        assert!(native_readonly::emit(&source, &candidate).is_ok());
        source.classes[0].fields[0].mode = FieldMode::Final;
        assert!(native_readonly::emit(&source, &candidate).unwrap_err().contains("field assignment"));
        source.classes[0].fields[0].mode = FieldMode::Constructor;
        source.classes[0].ctor.as_mut().unwrap().params.pop();
        assert!(native_readonly::emit(&source, &candidate).unwrap_err().contains("source constructor arity"));
    }

    const BRANCH: &str = "// atto-ownership: borrow-default-v1
define class Ticket as
    pub final int value;
    pub final int stamp = 2;
    pub constructor(int x) {
        if x > 0 do self.value=x*10;
        elif x eq 0 do self.value=41;
        else self.value=42; fi
    }
end
pub fnc main(): int { let t=Ticket::new(4); return t.value+t.stamp; }";

    #[test]
    fn native_final_initialized_by_every_arm_without_default_store() {
        let ir = compile_ir(BRANCH).unwrap();
        assert_eq!(ir, compile_ir(&BRANCH.replace("Ticket::new", "new Ticket")).unwrap());
        assert!(ir.contains("root_objects=1 root_payload_bytes=16"));
        assert_eq!(ir.matches("store i64 ").count(), 4);
        assert!(!ir.contains("store i64 0,"));
        let nested = BRANCH.replace("self.value=41;",
            "if x < 1 do self.value=41; else self.value=40; fi");
        assert!(compile_ir(&nested).is_ok());
        let all = BRANCH.replace("stamp = 2", "stamp")
            .replace("42; fi", "42; fi self.stamp=2;");
        assert!(compile_ir(&all).is_ok());
        assert!(compile_ir(&BRANCH.replace("stamp = 2", "stamp")).is_err());
    }

    #[test]
    fn native_final_tracks_highest_field_and_checks_unused_classes() {
        let fields = (0..31).map(|i| format!("pub final int f{i} = 1; ")).collect::<String>();
        let source = BRANCH.replace("pub final int stamp = 2;", "")
            .replace("pub final int value;", &format!("{fields}pub final int value;"))
            .replace("+t.stamp", "+t.f30");
        assert!(compile_ir(&source).unwrap().contains("root_payload_bytes=256"));
        let unused = source.replace("let t=Ticket::new(4); return t.value+t.f30;", "return 0;");
        assert!(compile_ir(&unused).is_ok());
        let err = compile_ir(&unused.replace("else self.value=42;", "")).unwrap_err();
        assert!(err.contains("not initialized on every constructor path"), "{err}");
        assert!(compile_ir(&source.replace("value;", "value; pub final int extra=0;")).is_err());
    }

    #[test]
    fn native_deferred_final_rejects_partial_paths_and_self_escape() {
        let helper = "\nfnc take_ticket(Ticket t): int { return t.value; }";
        assert!(compile_ir(&format!("{BRANCH}{helper}")).is_ok());
        let start = BRANCH.find("if x").unwrap();
        let end = BRANCH.find("42; fi").unwrap() + "42; fi".len();
        for body in [
            "", "if x > 0 do self.value=1; fi",
            "if x > 0 do self.value=1; fi self.value=2;",
            "self.value=1; if x > 0 do self.value=2; fi",
            "if x > 0 do self.value=1; else if x < 0 do self.value=2; fi fi",
            "self.value=self.value+1;", "self.value=take_ticket(self);",
            "self.stamp=3; self.value=1;",
        ] {
            let mut s = BRANCH.to_string();
            s.replace_range(start..end, body);
            s.push_str(helper);
            assert!(compile_ir(&s).is_err(), "{body}");
        }
        assert!(compile_ir(&BRANCH.replace("pub final int value;", "pub val int value;")).is_err());
        assert!(compile_ir(&BRANCH.replace("pub final int value;", "pub final mut int value;")).is_err());
    }

    #[test]
    fn native_two_final_fields_match_path_counts_for_all_256_placements() {
        // Each of four source positions can write neither, either, or both fields.
        let writes = ["", "self.value=40;", "self.stamp=2;", "self.value=40; self.stamp=2;"];
        let template = BRANCH.replace("stamp = 2", "stamp");
        let start = template.find("if x").unwrap();
        let end = template.find("42; fi").unwrap() + "42; fi".len();
        let mut accepted = 0;
        for bits in 0..256usize {
            let [before, yes, no, after] = [0, 2, 4, 6].map(|shift| (bits >> shift) & 3);
            // Count writes independently along each concrete path.
            let valid = [yes, no].iter().all(|&arm| [1, 2].iter().all(|&field|
                [before, arm, after].iter().filter(|&&mask| mask & field != 0).count() == 1));
            let mut source = template.clone();
            source.replace_range(start..end, &format!("{} if x > 0 do {} else {} fi {}",
                writes[before], writes[yes], writes[no], writes[after]));
            let result = compile_ir(&source);
            assert_eq!(result.is_ok(), valid, "{source} {:?}", result.err());
            accepted += usize::from(valid);
        }
        assert_eq!(accepted, 9);
    }

    #[test]
    fn native_constructor_reads_only_definitely_initialized_fields() {
        let source = "// atto-ownership: borrow-default-v1
define class Rectangle as
    pub final int width;
    pub final int height;
    pub final int area;
    pub constructor(int x, int y) {
        if x > 0 do self.width=x; else self.width=1; fi
        if self.width > 1 do self.height=y; else self.height=2; fi
        self.area=self.width*self.height;
    }
end
pub fnc main(): int { let r=Rectangle::new(6,7); return r.area; }";
        let ir = compile_ir(source).unwrap();
        assert_eq!(ir, compile_ir(&source.replace("Rectangle::new", "new Rectangle")).unwrap());
        assert!(ir.matches("load i64, ptr").count() >= 4);
        for invalid in [
            source.replace("else self.width=1;", ""),
            source.replace("self.width=x;", "self.width=self.width;"),
            source.replace("self.width > 1", "self.height > 1"),
            source.replace("self.width*self.height", "self.width+self.area"),
            source.replace("else self.width=1;", "elif self.width > 0 do self.width=1; else self.width=2;"),
        ] {
            assert!(compile_ir(&invalid).unwrap_err().contains("before definite initialization"), "{invalid}");
        }
        // A declaration initializer is visible before the first constructor write.
        assert!(compile_ir(&INIT.replace("x*10+y", "self.value+x")).is_ok());
    }

    #[test]
    fn native_constructor_cannot_escape_or_repeat_writes() {
        for body in [
            "self.value=x; self.value=y;",
            "self.value=get(self);",
            "stdio.println(y); self.value=x;",
            "self.value=x/y;",
        ] {
            assert!(compile_ir(&INIT.replace("self.value=x*10+y;", body)).is_err(), "{body}");
        }
    }
    const SOURCE: &str = "// atto-ownership: borrow-default-v1\ndefine class Parcel as pub let int padding = 99; pub let int value = 21; end\nfnc get(Parcel p): int { return p.value; }\nfnc forward(Parcel p): int { return get(p); }\npub fnc main(): int { let p = new Parcel(); return forward(p) + get(p); }";

    #[test]
    fn native_virtual_new_preserves_allocation_count_and_admission() {
        let qualified = SOURCE.replace("new Parcel()", "Parcel::new()");
        let ir = compile_ir(&qualified).unwrap();
        assert_eq!(ir, compile_ir(SOURCE).unwrap());
        let two = qualified.replace("return forward(p) + get(p);",
            "let q = Parcel::new(); return forward(p) + get(q);");
        let pair = compile_ir(&two).unwrap();
        assert_eq!(pair.matches("alloca ").count(), 2);
        assert!(pair.contains("root_objects=2 root_payload_bytes=32"));
        for invalid in ["Parcel::make()", "Parcel::new(1)", "Missing::new()"] {
            assert!(compile_ir(&qualified.replace("Parcel::new()", invalid)).is_err());
        }
    }

    #[test]
    fn native_readonly_pointer_is_incoming_ssa_and_root_object_is_allocated_once() {
        let ir = compile_ir(SOURCE).expect("closed native readonly source");
        assert!(ir.contains("define internal i64 @atto_ro_f0(ptr %arg0)"));
        assert!(ir.contains("getelementptr i8, ptr %arg0, i64 8"));
        assert!(ir.contains("call i64 @atto_ro_f0(ptr %arg0)"));
        assert_eq!(ir.matches("alloca ").count(), 1);
        assert!(!ir.contains("alloca ptr") && !ir.contains("store ptr") && !ir.contains("load ptr"));
        assert!(!ir.contains("noalias"));
        assert!(compile_ir(&SOURCE.replace("// atto-ownership: borrow-default-v1\n", "")).is_err());
    }

    #[test]
    fn native_readonly_receipt_tracks_typed_objects_and_direct_calls() {
        let ir = compile_ir(SOURCE).expect("readonly source");
        assert!(ir.contains("; ATTO_READONLY_RESOURCE_V1 root_objects=1 root_payload_bytes=16 guest_call_depth=3 heap_ops=0"));
        let leaf = SOURCE.replace("return forward(p) + get(p);", "return get(p) + get(p);");
        let ir = compile_ir(&leaf).expect("shallower reachable call graph");
        assert!(ir.contains("; ATTO_READONLY_RESOURCE_V1 root_objects=1 root_payload_bytes=16 guest_call_depth=2 heap_ops=0"));
        let wider = SOURCE.replace("pub let int value = 21;", "pub let int value = 21; pub let int extra = 0;");
        let ir = compile_ir(&wider).expect("wider readonly object");
        assert!(ir.contains("; ATTO_READONLY_RESOURCE_V1 root_objects=1 root_payload_bytes=24 guest_call_depth=3 heap_ops=0"));
        let denied = SOURCE.replace("return p.value;", "return p.unknown;");
        assert!(compile_ir(&denied).is_err());
    }

    #[test]
    fn native_readonly_fails_closed_on_escaping_or_unproved_shapes() {
        for s in [
            SOURCE.replace("return get(p);", "return forward(p);"),
            SOURCE.replace("return get(p);", "let q = p; return get(q);"),
            SOURCE.replace("return get(p);", "return get(new Parcel());"),
            SOURCE.replace("return p.value;", "p.value = 42; return p.value;"),
            SOURCE.replace("return forward(p) + get(p);", "return forward(new Parcel());"),
            SOURCE.replace("int padding = 99", "int padding = 198 / 2"),
            SOURCE.replace("int padding = 99", "int padding = Integer.div_trunc(198, 2)"),
        ] {
            assert!(compile_ir(&s).is_err(), "{s}");
        }
    }
}

#[cfg(test)]
mod native_mixed_scalar_ssa_tests {
    use super::*;
    const MIXED: &str = "// atto-ownership: borrow-default-v1\ndefine class Parcel as pub let int padding = 99; pub let int value = 20; end\nfnc sum(Parcel a, int n, Parcel b): int { val int left = a.value + n; val int right = b.value; return left + right; }\nfnc forward(Parcel p, int n): int { val int result = sum(p, n, p); return result; }\npub fnc main(): int { let p = new Parcel(); val int n = 2; return forward(p, n); }";

    #[test]
    fn readonly_mixed_parameters_and_locals_are_direct_ssa() {
        let ir = compile_ir(MIXED).expect("mixed reference scalar profile");
        assert!(ir.contains("define internal i64 @atto_ro_f0(ptr %arg0, i64 %arg1, ptr %arg2)"));
        assert!(ir.contains("call i64 @atto_ro_f0(ptr %arg0, i64 %arg1, ptr %arg0)"));
        assert_eq!(ir.matches("alloca ").count(), 1);
        assert!(!ir.contains("alloca ptr") && !ir.contains("store ptr") && !ir.contains("load ptr"));
        assert!(!ir.contains("noalias"));
    }

    #[test]
    fn readonly_mixed_parameters_deny_rebinding_and_unproved_shapes() {
        for bad in [
            MIXED.replace("val int left", "let int left").replace("val int right", "set left <- 1; val int right"),
            MIXED.replace("val int result = sum(p, n, p);", "let q = p; val int result = sum(q, n, p);"),
            MIXED.replace("sum(p, n, p)", "sum(p, n, new Parcel())"),
            MIXED.replace("Parcel a, int n", "Parcel a, int mut n"),
            MIXED.replace("val int left = a.value + n;", "stdio.print(1); val int left = a.value + n;"),
        ] {
            assert!(compile_ir(&bad).is_err(), "{bad}");
        }
    }
}

#[cfg(test)]
mod hosted_fp64_tests {
    use super::*;
    #[test]
    fn hosted_fp64_lowers_exact_literals_and_arithmetic() {
        let source = "pub fnc main(): int { val float a = 1.5; val float b = -0.25; val float c = a*b + 2.0; if c neq 1.625 then return 7; fi return 42; }";
        let ir = compile_ir(source).expect("hosted scalar float");
        for token in ["0x3FF8000000000000", "fneg double", "fmul double", "fadd double", "fcmp une double", "alloca double"] {
            assert!(ir.contains(token), "missing {token}: {ir}");
        }
        assert!(!ir.contains(" fast "));
        assert!(compile_ir_with_profile(source, LibraryProfile::FreestandingCore).is_err());
    }
    #[test]
    fn slash_is_ieee_division_and_never_an_int() {
        let ir = compile_ir("fnc q(int a, int b): float { return a / b; } pub fnc main(): int { if q(1, 0) > 1.0 then return 42; fi return 1; }")
            .expect("int / int is a float");
        assert_eq!(ir.matches("sitofp i64").count(), 2, "{ir}");
        assert!(ir.contains("fdiv double"), "{ir}");
        assert!(!ir.contains("sdiv"), "{ir}");
        assert!(compile_ir("pub fnc main(): int { val int n = 4 / 2; return n; }").is_err());
        // Two ints reach a float without any float in the source.
        assert!(compile_ir_with_profile("pub fnc main(): int { if 1 / 2 < 1 / 1 then return 42; fi return 1; }",
            LibraryProfile::FreestandingCore).is_err());
        let ir = compile_ir("pub fnc main(): int { return Integer.div_trunc(85, 2); }").expect("whole-number division");
        assert!(ir.contains("sdiv i64 85, 2") && !ir.contains("fdiv"), "{ir}");
    }
    #[test]
    fn immutable_float_write_remains_rejected() {
        assert!(compile_ir("pub fnc main(): int { val float a = 1.0; set a <- 2.0; return 42; }").is_err());
    }
}

#[cfg(test)]
mod debug_probes_v1_tests {
    use super::*;

    #[test]
    fn default_compile_emits_zero_debug_probes() {
        let ir = compile_ir("pub fnc main(): int { return 42; }").expect("default compile");
        assert!(!ir.contains("__atto_dbg_"), "default IR must not contain debug probes: {ir}");
        assert!(!ir.contains("%AttoDbgAllocEvent"), "default IR must not declare probe types: {ir}");
    }

    #[test]
    fn emit_debug_probes_declares_c_abi_hooks_and_safepoints() {
        let source = "fnc helper(int x): int { return x + 1; } pub fnc main(): int { return helper(41); }";
        let ir = compile_ir_with_debug_probes(source, LibraryProfile::Hosted, None, true)
            .expect("debug probes compile");
        for expected in [
            "%AttoDbgAllocEvent = type { i64, i64, i64, i32, i64, i64 }",
            "declare void @__atto_dbg_on_alloc(ptr)",
            "declare void @__atto_dbg_on_reclaim(i64, i32)",
            "declare void @__atto_dbg_on_actor_enter(i64, i64)",
            "declare void @__atto_dbg_safepoint(i32)",
            "call void @__atto_dbg_safepoint(i32 1)",
            "call void @__atto_dbg_safepoint(i32 2)",
        ] {
            assert!(ir.contains(expected), "missing `{expected}` in IR:\n{ir}");
        }
    }

    #[test]
    fn actor_receive_emits_actor_enter_probe_only_when_enabled() {
        let source = r#"
            define actor Ping as
                receive(ActorMail<int> message): void { stdio.println(message.value); return; }
            end
            pub fnc main(): int {
                val p = spawn Ping();
                p.send(42);
                return 0;
            }
        "#;
        let default_ir = compile_ir(source).expect("default actor compile");
        assert!(!default_ir.contains("__atto_dbg_"), "default actor IR must omit probes");

        let probed_ir = compile_ir_with_debug_probes(source, LibraryProfile::Hosted, None, true)
            .expect("probed actor compile");
        assert!(probed_ir.contains("define void @atto_actor_receive"));
        assert!(probed_ir.contains("call void @__atto_dbg_on_actor_enter(i64 %dbg_actor_id, i64 0)"), "{probed_ir}");
    }

    /// The site table of a probed compile, as `line kind symbol fields`.
    /// A function entry is reported on the line of its first statement.
    fn sites(source: &str) -> Vec<String> {
        let ir = compile_ir_with_debug_probes(source, LibraryProfile::Hosted, None, true).expect("probed compile");
        let text = ir.split("@__atto_dbg_manifest = ").nth(1).unwrap().split("c\"").nth(1).unwrap().split("\"\n").next().unwrap()
            .replace("\\22", "\"").replace("\\5C", "\\");
        let field = |site: &str, name: &str| site.split(&format!("\"{name}\":")).nth(1).unwrap().split([',', '}']).next().unwrap().trim_matches('"').to_string();
        let table: Vec<String> = text.split("{\"ordinal\":").skip(1).map(|site| {
            let fields: Vec<String> = site.split("{\"name\":\"").skip(1).map(|f| {
                let (name, rest) = f.split_once('"').unwrap();
                format!("{name}:{}", rest.split('"').nth(3).unwrap())
            }).collect();
            format!("{} {} {} {}", field(site, "line"), field(site, "kind"), field(site, "symbol"), fields.join(",")).trim_end().to_string()
        }).collect();
        assert!(ir.contains(&format!("@__atto_dbg_armed = internal global [{} x i8] zeroinitializer", table.len())), "one byte for each site");
        for site in 0..table.len() {
            assert!(ir.contains(&format!("@__atto_dbg_fire_v1(i32 {site}, ")), "site {site} has a guard");
        }
        table
    }

    #[test]
    fn every_statement_is_a_site_with_the_scalars_in_scope() {
        let source = "\
fnc fee(int subtotal, bool member): int {
    let cost = 500;
    if member then
        set cost <- 250;
    fi
    return cost;
}
pub fnc main(): int {
    let total = 0;
    for (let i = 0; i < 3; set i <- i + 1) {
        set total <- total + fee(i, true);
    }
    return total;
}";
        let found = sites(source);
        for expected in ["2 fn_entry fee subtotal:int,member:bool", "2 statement fee subtotal:int,member:bool",
            "3 statement fee subtotal:int,member:bool,cost:int", "4 statement fee subtotal:int,member:bool,cost:int",
            "6 statement fee subtotal:int,member:bool,cost:int", "9 fn_entry main", "9 statement main",
            "11 statement main total:int,i:int", "13 statement main total:int"] {
            assert!(found.iter().any(|s| s == expected), "missing `{expected}` in {found:#?}");
        }
        assert!(!found.iter().any(|s| s.starts_with("5 ") || s.starts_with("7 ")), "closing lines are not statements: {found:#?}");
    }

    #[test]
    fn an_inner_name_hides_the_outer_one() {
        let source = "\
pub fnc main(): int {
    val int n = 1;
    if n == 1 then
        val bool n = true;
        if n then return 7; fi
    fi
    return n;
}";
        let found = sites(source);
        assert!(found.iter().any(|s| s == "5 statement main n:bool"), "{found:#?}");
        assert!(found.iter().any(|s| s == "7 statement main n:int"), "{found:#?}");
    }

    #[test]
    fn names_without_a_readable_value_still_hide_outer_ones() {
        let source = "\
fnc f(int n): int {
    val float n = 1.5;
    return 7;
}
pub fnc main(): int { return f(1); }";
        let found = sites(source);
        assert!(found.iter().any(|s| s == "2 statement f n:int"), "{found:#?}");
        assert!(found.iter().any(|s| s == "3 statement f"), "the float hides the parameter: {found:#?}");
    }

    #[test]
    fn a_sync_task_with_statements_compiles() {
        let source = "\
pub fnc main(): int {
    let int n = 0;
    val int r = sync task<int> {
        set n <- 2;
        return 40;
    };
    return n + r;
}";
        let found = sites(source);
        assert!(found.iter().any(|s| s == "4 statement main n:int"), "{found:#?}");
        assert!(found.iter().any(|s| s == "7 statement main n:int,r:int"), "{found:#?}");
    }

    #[test]
    fn a_leading_block_is_the_line_of_entry() {
        let source = "\
pub fnc main(): int {
    block {
        val int once = 1;
    }
    return 0;
}";
        let found = sites(source);
        assert!(found.iter().any(|s| s == "3 fn_entry main"), "{found:#?}");
    }

    #[test]
    fn rewritten_actor_source_keeps_its_lines() {
        let source = include_str!("../compiler/actor-init/native.atto");
        let found = sites(source);
        assert!(found.iter().any(|s| s == "6 statement attoInternalInitStart"), "the statement of on_start: {found:#?}");
        assert!(found.iter().any(|s| s == "18 statement main step:int"), "the spawn: {found:#?}");
        assert!(!found.iter().any(|s| s.starts_with("1 ") || s.contains('$') || s.contains("slot")), "{found:#?}");
        let helpers = found.iter().filter(|s| s.contains("InitSite")).count();
        assert_eq!(helpers, found.iter().filter(|s| s.starts_with("0 fn_entry attoInternalInitSite")).count(), "{found:#?}");
    }

    #[test]
    fn a_program_without_hooks_is_refused() {
        let source = include_str!("../tests/fixtures/reactive-branch.atto");
        compile_ir(source).expect("plain compile");
        let error = compile_ir_with_debug_probes(source, LibraryProfile::Hosted, None, true).unwrap_err();
        assert!(error.contains("E_DEBUG_PROBES_PROFILE"), "{error}");
    }

    #[test]
    fn every_turn_starts_with_an_empty_frame_list() {
        let source = include_str!("../compiler/actor-init/native.atto");
        let ir = compile_ir_with_debug_probes(source, LibraryProfile::Hosted, None, true).unwrap();
        for entry in ["@atto_actor_init(", "@atto_actor_receive("] {
            let body = ir.split(&format!("define void {entry}")).nth(1).unwrap().split("switch").next().unwrap();
            assert!(body.contains("store ptr null, ptr @__atto_dbg_top"), "{entry}: {body}");
        }
    }

    #[test]
    fn an_actor_turn_has_its_own_entry_kind() {
        let source = "\
define actor Ping as
    receive(ActorMail<int> message): void {
        stdio.println(message.value);
        return;
    }
end
pub fnc main(): int {
    val p = spawn Ping();
    p.send(42);
    return 0;
}";
        let found = sites(source);
        assert!(found.iter().any(|s| s == "3 actor_receive Ping.receive message:int"), "{found:#?}");
        assert!(found.iter().any(|s| s == "4 statement Ping.receive message:int"), "{found:#?}");
    }

    #[test]
    fn a_probed_program_differs_only_in_probes() {
        // Same functions, same calls and the same exits, with and without probes.
        let source = "fnc half(int n): int { if n < 2 then return n; fi return half(n - 2); } pub fnc main(): int { return half(41); }";
        let plain = compile_ir(source).unwrap();
        let probed = compile_ir_with_debug_probes(source, LibraryProfile::Hosted, None, true).unwrap();
        for text in ["define ", "call i64 @atto_func_", "ret i64"] {
            assert_eq!(plain.matches(text).count(), probed.matches(text).count(), "{text}");
        }
        assert!(probed.contains("load atomic i8") && !plain.contains("load atomic i8"));
    }
}

#[cfg(test)]
mod map_entry_feature_admission_tests {
    use super::compile_ir;

    #[test]
    fn first_class_dual_ascriptions_fail_closed_until_real_guest_lowering() {
        let source = include_str!("../tests/fixtures/map-entry/dual-entry-add.atto");
        let error = compile_ir(source).expect_err("no native Map/Entry guest lowering exists");
        assert!(error.contains("E_UNSUPPORTED_MAP_ENTRY"), "{error}");
    }

    #[test]
    fn empty_typed_map_fails_closed_instead_of_emitting_scalar_stub() {
        let source = include_str!("../tests/fixtures/map-entry/empty-map.atto");
        let error = compile_ir(source).expect_err("typed Map cannot be lowered as scalar");
        assert!(error.contains("E_UNSUPPORTED_MAP_ENTRY"), "{error}");
    }

    #[test]
    fn quoted_operator_text_does_not_impersonate_entry_tokens() {
        let source = include_str!("../tests/fixtures/map-entry/string-pseudocode.atto");
        let error = compile_ir(source).expect_err("string guest runtime is unsupported here");
        assert!(!error.contains("E_UNSUPPORTED_MAP_ENTRY"), "{error}");
    }

    #[test]
    fn comments_do_not_impersonate_map_or_entry_tokens() {
        let source = include_str!("../tests/fixtures/map-entry/comment-pseudocode.atto");
        let ir = compile_ir(source).expect("ordinary scalar guest should remain executable");
        assert!(ir.contains("define i32 @main"), "{ir}");
    }

    #[test]
    fn record_and_struct_string_indexes_name_the_missing_feature() {
        for (source, expected) in [
            (include_str!("../tests/fixtures/map-entry/record-static-write.atto"), "E_UNSUPPORTED_RECORD"),
            (include_str!("../tests/fixtures/map-entry/struct-bracket-denied.atto"), "E_UNSUPPORTED_INDEX_WRITE"),
        ] {
            let error = compile_ir(source).expect_err("index write is not lowered");
            assert!(error.contains(expected), "{error}");
        }
    }

    #[test]
    fn unrelated_syntax_errors_keep_their_own_diagnostic() {
        let error = compile_ir("pub fnc main(): int { return (42; }").unwrap_err();
        assert!(!error.contains("E_UNSUPPORTED_"), "{error}");
    }
}
