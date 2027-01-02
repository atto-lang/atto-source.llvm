//! Name resolution and type checking: AST -> typed IR.
//!
//! Rules follow the reference compilers and the spec:
//! * `int` is a signed 64-bit integer (spec 17, LLVM `i64`), arithmetic is
//!   checked and overflow panics (spec 17 TARGET (decided); LLVM traps).
//! * conditions must be `bool`; there is no truthiness (spec 17).
//! * `val`/`const` bindings and parameters are immutable; `let` and
//!   `type mut name` parameters are reassignable (grammar.ebnf, Java).
//! * top-level overload identity is name + arity (Java reference).
//! * a non-void function must return on every path (Java reference).
//! * `int / int` is rejected: its result type is undecided (spec S-25; Java
//!   yields `float`, LLVM rejects).

use std::collections::{BTreeMap, BTreeSet};

use crate::ast::*;
use crate::actor_send_effect_graph::{audit_effect, EffectNode};
use crate::diag::{Diagnostic, Pos};

mod generator_lower;

/// Shared identity check for ordinary and early specialized guest admission.
pub fn reserved_top_level_function_name(name: &str) -> bool {
    matches!(name, "And" | "Or" | "Xor" | "stdio" | "Ok" | "Err" | "Some" | "None")
}

pub const MAX_LOCALS: usize = 1024;
/// Fixed-size i64 continuation slots; all guest generator frames use one size.
pub const GENERATOR_MAX_LIVE_I64_LOCALS: usize = 16;
pub const MAX_STRING_DATA: usize = 32 * 1024;

#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub enum Import {
    PrintI64,
    PrintBool,
    PrintStr,
    PrintNewline,
    /// `print_f64(f64)`: the host renders it like Java `Double.toString`
    PrintF64,
    /// `actor_spawn(type: i32) -> i32`: start one actor, return its reference
    ActorSpawn,
    /// `actor_send(ref: i32, value: i64)`: enqueue one message
    ActorSend,
    /// `actor_send_result(ref: i32, value: i64) -> i64`: the same, and say what
    /// became of it: its sequence number, or minus the code of a `SendError`
    ActorSendResult,
    /// `actor_init_put(value: i64, index: i32)`: a starting value for the next spawn
    ActorInitPut,
    /// `actor_init_get(index: i32) -> i64`: a starting value of this actor
    ActorInitGet,
}

impl Import {
    pub const ALL: [Import; 10] = [
        Import::PrintI64,
        Import::PrintBool,
        Import::PrintStr,
        Import::PrintNewline,
        Import::PrintF64,
        Import::ActorSpawn,
        Import::ActorSend,
        Import::ActorSendResult,
        Import::ActorInitPut,
        Import::ActorInitGet,
    ];
    pub fn name(self) -> &'static str {
        match self {
            Import::PrintI64 => "print_i64",
            Import::PrintBool => "print_bool",
            Import::PrintStr => "print_str",
            Import::PrintNewline => "print_newline",
            Import::PrintF64 => "print_f64",
            Import::ActorSpawn => "actor_spawn",
            Import::ActorSend => "actor_send",
            Import::ActorSendResult => "actor_send_result",
            Import::ActorInitPut => "actor_init_put",
            Import::ActorInitGet => "actor_init_get",
        }
    }
}

/// One step of printing an object as `Name{a=1, b=true}` (Java format).
#[derive(Clone, Debug)]
pub enum PrintPiece {
    /// string data at `(offset, len)`
    Str(u32, u32),
    /// field at byte offset, printed as int or bool
    Field(u32, Type),
}

/// String operations lowered to module helpers.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum StrOp {
    Eq,
    StartsWith,
    EndsWith,
    Contains,
    Trim,
    /// `a + b`: allocates the result on the bump heap
    Concat,
    /// Java `String.compareTo` sign (-1, 0, 1) as an int
    Cmp,
}

#[derive(Clone, Debug)]
pub enum TExpr {
    I64(i64),
    F64(f64),
    Bool(bool),
    /// string value `offset << 32 | len` into the module's string data
    StrConst(u32, u32),
    /// `int` widened to `float` (Java numeric promotion)
    IntToFloat(Box<TE>),
    FNeg(Box<TE>),
    /// string helper call; `Eq` and the predicates take `arg`, `Trim` does not
    Str(StrOp, Box<TE>, Option<Box<TE>>),
    /// print a string value; `tmp` is an i64 scratch local holding it
    PrintStrVal {
        value: Box<TE>,
        tmp: u32,
        newline: bool,
    },
    Local(u32),
    Neg(Box<TE>),
    Not(Box<TE>),
    /// operand type is the type of `l`
    Bin(BinOp, Box<TE>, Box<TE>),
    Ternary(Box<TE>, Box<TE>, Box<TE>),
    /// Explicit typed IR boundary for caller-inline task execution. Never spawn.
    InlineTask { body: Vec<TStmt>, value: Option<Box<TE>> },
    Call(u32, Vec<TE>),
    /// Eager Boolean exclusive or: both operands, left first. `And`/`Or` have
    /// no node of their own; they short-circuit, so they lower to `Ternary`.
    Xor(Box<TE>, Box<TE>),
    /// `stdio.print` / `stdio.println` of an int or bool value
    Print {
        value: Box<TE>,
        newline: bool,
    },
    /// `stdio.print` / `stdio.println` of a string literal at data offset
    PrintStr {
        offset: u32,
        len: u32,
        newline: bool,
    },
    /// enum variant ordinal (i32)
    EnumVal(u32),
    /// Immutable tagged ADT value: 16-byte allocation, i32 tag at 0,
    /// i64 payload at 8; no payload for None. tmp is a fresh i32 local.
    AdtNew { tag: u32, payload: Option<Box<TE>>, tmp: u32 },
    /// Typed prefix trap: the operand is evaluated exactly once before
    /// allocating Some; only the private guest ordinary-throw tag yields None.
    /// All temporaries are function-local to avoid shared error state.
    Trap {
        value: Box<TE>,
        value_tmp: u32,
        some_tmp: u32,
        none_tmp: u32,
    },
    /// Compare the discriminant with a known variant tag.
    AdtIs { obj: Box<TE>, tag: u32 },
    /// Payload read, admissible only inside the tag-matched arm.
    AdtPayload(Box<TE>),
    /// Evaluate a tagged ADT once. On failure return its original handle from
    /// the enclosing function; on success leave the i64 payload on the stack.
    AdtPropagate { source: Box<TE>, tmp: u32, success_tag: u32 },
    /// load a field of a class instance
    FieldGet {
        obj: Box<TE>,
        offset: u32,
    },
    /// read an actor-state global
    GlobalGet(u32),
    /// bump-allocate a zeroed object of `n` bytes; panics when the heap is full
    Alloc(u32),
    /// start an actor of the given type with these `(index, value)` starting
    /// values. They are evaluated in this order, which is the source's.
    Spawn(u32, Vec<(u32, TE)>),
    /// enqueue `value` (int, or bool widened to i64) on an actor's mailbox.
    /// With `answer` it gives a `SendResult`, else nothing.
    Send {
        target: Box<TE>,
        value: Box<TE>,
        answer: bool,
    },
    /// print an object; `tmp` is an i32 scratch local holding it
    PrintObj {
        obj: Box<TE>,
        tmp: u32,
        pieces: Vec<PrintPiece>,
        newline: bool,
    },
}

#[derive(Clone, Debug)]
pub struct TE {
    pub e: TExpr,
    pub ty: Type,
}

#[derive(Clone, Debug)]
pub enum TStmt {
    Set(u32, TE),
    /// Checked scalar initializer, separate from scratch zeroing and reassignment.
    InitializeField(u32, TE, u32),
    /// store `value` into the field at `offset` of `obj`
    FieldSet {
        obj: TE,
        offset: u32,
        ty: Type,
        value: TE,
    },
    /// assign an actor-state global
    GlobalSet(u32, TE),
    Expr(TE),
    /// A guest Error(message) carried by a private Wasm exception tag.
    Throw(TE),
    Return(Option<TE>),
    /// Pull-driven iterator loop; handle is owned by this loop, and closed
    /// at DONE, early break, or before a function-level return.
    ForIn {
        source: TE,
        handle_slot: u32,
        value_slot: u32,
        body: Vec<TStmt>,
    },
    If(Vec<(TE, Vec<TStmt>)>, Option<Vec<TStmt>>),
    /// `while`, `loop` and C-style `for`: `cond` absent means unconditional;
    /// `update` runs after the body and after `continue`.
    Loop {
        cond: Option<TE>,
        body: Vec<TStmt>,
        update: Vec<TStmt>,
    },
    Break,
    Continue,
    Block(Vec<TStmt>),
    /// a path the checker proved impossible (after an exhaustive match)
    Unreachable,
    /// Debug-build statement site, present only after `check_with_debug_sites`.
    /// It observes the named scalar slots and never changes them.
    DebugSite { pos: Pos, visible: Vec<(String, u32, Type)> },
}

#[derive(Clone, Debug)]
pub struct TFunc {
    pub name: String,
    pub params: Vec<Type>,
    pub ret: Type,
    /// declared locals after the parameters
    pub locals: Vec<Type>,
    pub body: Vec<TStmt>,
}

/// Typed, bounded suspension instructions for the admitted guest-Wasm profile.
/// Each instruction is addressed by a stable generator resume PC.
#[derive(Clone, Debug)]
pub enum TGenStep {
    Yield(TE),
    Delegate { function: u32, arg: TGenArg },
    CountTo { start: i64 },
    Set { local: u32, value: TE },
    Guard { condition: TE, on_false: u32 },
    Jump { to: u32 },
    Done,
}

#[derive(Clone, Copy, Debug)]
pub enum TGenArg {
    None,
    Literal(i64),
    Parameter,
}

#[derive(Clone, Debug)]
pub struct TGenerator {
    pub function: u32,
    pub steps: Vec<TGenStep>,
    /// Number of arena-resident i64 locals retained across next() calls.
    pub locals: u32,
    /// Bitset of locals live after each resume PC for typed CFG plans.
    /// An empty vector is the legacy CountTo/yield* specialization.
    pub live_after: Vec<u16>,
}

/// One actor type: its state initializers and receive handler.
#[derive(Clone, Debug)]
pub struct TActor {
    pub name: String,
    /// `(state global, initializer)` in declaration order.
    pub inits: Vec<(u32, TE)>,
    /// Function index of `receive(value: i64, sequence: i64)`.
    pub receive: Option<u32>,
    pub start: Option<TStart>,
}

/// `on_start`: runs once, after `inits` and before the first message. It only
/// reads its starting values and sets state, so a host that keeps the state of
/// a failed actor does not run it again.
#[derive(Clone, Copy, Debug)]
pub struct TStart {
    /// Function index. It takes the starting values, in declaration order.
    pub func: u32,
    pub values: u32,
}

#[derive(Clone, Debug)]
pub struct TProgram {
    pub funcs: Vec<TFunc>,
    pub generators: Vec<TGenerator>,
    pub main: u32,
    pub imports: Vec<Import>,
    pub data: Vec<u8>,
    /// Classes exist: the module owns a bounded bump heap.
    pub heap: bool,
    /// Types of the actor-state globals, indexed by `TExpr::GlobalGet`.
    pub globals: Vec<Type>,
    pub actors: Vec<TActor>,
    /// String values exist: the module carries memory and the string helpers.
    pub strings: bool,
    /// Emit one module-private Wasm EH tag only when ordinary throw/trap exists.
    pub guest_eh: bool,
}

/// Size in bytes of every field slot in a class instance.
pub const FIELD_BYTES: u32 = 8;

struct FieldInfo {
    name: String,
    ty: Type,
    public: bool,
    mode: FieldMode,
    referent_mutable: bool,
    fixed_val: bool,
    /// byte offset (classes) or state global (actors)
    slot: u32,
}

#[derive(Clone)]
struct MethodInfo {
    name: String,
    public: bool,
    is_static: bool,
    mutable_receiver: bool,
    idx: u32,
    params: Vec<Type>,
    ret: Type,
}

struct ClassInfo {
    name: String,
    immutable_leaf: bool,
    closed_copy_tree: bool,
    fields: Vec<FieldInfo>,
    methods: Vec<MethodInfo>,
    new_idx: u32,
    shallow_idx: Option<u32>,
    deep_idx: Option<u32>,
    ctor_idx: Option<u32>,
    ctor_params: Vec<Type>,
}

struct ActorInfo {
    name: String,
    fields: Vec<FieldInfo>,
    methods: Vec<MethodInfo>,
    receive_idx: Option<u32>,
    start_idx: Option<u32>,
    payload: Type,
    /// Names of the starting values.
    values: Vec<String>,
}

/// Program-wide declaration tables shared by every body check.
struct Globals<'a> {
    sigs: BTreeMap<(String, usize), (u32, Vec<Type>, Type)>,
    overloads: BTreeMap<(String, usize), Vec<(u32, Vec<Type>, Type)>>,
    presence_families: BTreeMap<String, Vec<(u32, Vec<crate::call_presence_v2::Formal>, Type)>>,
    names: BTreeMap<String, Vec<usize>>,
    exclusive_mutators: BTreeSet<u32>,
    classes: Vec<ClassInfo>,
    enums: &'a [EnumDecl],
    actors: Vec<ActorInfo>,
    type_names: &'a [(String, Pos)],
    native_readonly_candidate: bool,
    native_portable_provider_candidate: bool,
    debug_sites: bool,
}

/// Where the code being checked lives.
#[derive(Clone, Copy, PartialEq, Eq)]
enum Owner {
    TopLevel,
    /// class `c`: `ctor` for the constructor body; static methods have no self
    Class {
        c: u32,
        ctor: bool,
        is_static: bool,
    },
    /// actor `a`; state is reached through `self`
    Actor {
        a: u32,
    },
    /// a field initializer: constant expressions only
    FieldInit {
        actor: bool,
    },
}

struct Local {
    name: String,
    slot: u32,
    ty: Type,
    mutable: bool,
    /// `Some(payload)` for the `ActorMail<T>` parameter of receive
    mail: Option<Type>,
    /// the state loan of a `handle_state` guard; it has no slot and is no value
    state: bool,
}

/// What a name with a payload in `Local::mail` stands for: the starting values
/// in `on_start`, which are no message, have the payload `void`.
const START_VALUES: Option<Type> = Some(Type::Void);

struct FnCx<'a> {
    g: &'a Globals<'a>,
    owner: Owner,
    ret: Type,
    scopes: Vec<Vec<Local>>,
    locals: Vec<Type>,
    nparams: u32,
    loops: u32,
    /// First slot declared inside each enclosing loop body.
    loop_floors: Vec<u32>,
    /// Immutable integer parameter proved positive by the immediately preceding terminal guard.
    return_divisor: Option<u32>,
    /// Only a statically untaken ternary arm may contain unproved signed division.
    /// Both arms still undergo ordinary type, name and ownership checking.
    dead_division_arm: bool,
    /// Class-typed locals whose value has been moved out.
    moved: BTreeSet<u32>,
    // Monotonic proof: fresh locally allocated roots, never parameters or
    // reassigned bindings. Conservative across all control-flow branches.
    fresh_copy_roots: BTreeSet<u32>,
    nested_linear: bool,
    /// Inside a `handle_state` guard: whether it is `critical-write`.
    guard: Option<bool>,
    mutable_method_receiver: bool,
    nested_groups: BTreeMap<(u32, u32), u64>,
    next_nested_group: u64,
    imports: &'a mut Vec<Import>,
    data: &'a mut Vec<u8>,
}

type R<T> = Result<T, Diagnostic>;

fn string_member_err(name: &str, pos: Pos) -> Diagnostic {
    match name {
        "replace_literal" | "split_literal" | "is_identifier" | "is_route_segment" => Diagnostic::new(
            pos,
            "E_UNSUPPORTED",
            format!("string.{name} is not supported by the browser compiler yet"),
        ),
        _ => Diagnostic::new(pos, "E_UNBOUND", format!("unknown string member '{name}'")),
    }
}

/// Direct `self.field` in an actor, refused since the owner ruling of 2026-12-31.
fn direct_state(field: &str, pos: Pos) -> Diagnostic {
    Diagnostic::new(pos, "E_SEALED", format!(
        "actor fields are sealed, so 'self.{field}' is refused; use self.handle_state(critical-read |s| -> s.{field}) or critical-write"))
}

fn type_err(pos: Pos, msg: impl Into<String>) -> Diagnostic {
    Diagnostic::new(pos, "E_TYPE", msg)
}

impl Globals<'_> {
    fn tn(&self, t: Type) -> String {
        match t {
            Type::Class(i) => self.classes[i as usize].name.clone(),
            Type::Enum(i) => self.enums[i as usize].name.clone(),
            Type::ActorRef(i) => format!("ActorRef<{}>", self.actors[i as usize].name),
            Type::Named(i) | Type::NamedRef(i) => self.type_names[i as usize].0.clone(),
            t => t.name().to_string(),
        }
    }

    fn class(&self, name: &str) -> Option<u32> {
        self.classes.iter().position(|c| c.name == name).map(|i| i as u32)
    }
    fn enum_(&self, name: &str) -> Option<u32> {
        self.enums.iter().position(|c| c.name == name).map(|i| i as u32)
    }
    fn actor(&self, name: &str) -> Option<u32> {
        self.actors.iter().position(|c| c.name == name).map(|i| i as u32)
    }
}

/// The codes of a `SendError` and what its `message` says. The codes are those
/// of the general actors in NativeSourceMailActorsV1.h; programs must not depend
/// on the words.
const SEND_ERRORS: [(i64, &str); 3] = [
    (2, "CLOSED: the actor is stopping"),
    (1, "FULL: the mailbox is full"),
    (3, "TERMINATED: the actor has ended"),
];

/// Whether a `SendResult` is `Ok`, or with `want` false, whether it is `Err`.
fn send_accepted(result: TE, want: bool) -> TE {
    let zero = TE { e: TExpr::I64(0), ty: Type::Int };
    let op = if want { BinOp::Ge } else { BinOp::Lt };
    TE { e: TExpr::Bin(op, Box::new(TE { ty: Type::Int, ..result }), Box::new(zero)), ty: Type::Bool }
}

/// Resolve parser type names against the declaration tables.
fn resolve(t: Type, type_names: &[(String, Pos)], classes: &[String], enums: &[EnumDecl], actors: &[String]) -> R<Type> {
    Ok(match t {
        Type::Named(i) => {
            let (n, pos) = type_names.get(i as usize).ok_or_else(|| {
                Diagnostic::new(Pos::default(), "E_TYPE_INDEX",
                    format!("unrelocated or out-of-bounds named type index {i}"))
            })?;
            if let Some(c) = classes.iter().position(|c| c == n) {
                Type::Class(c as u32)
            } else if let Some(e) = enums.iter().position(|e| e.name == *n) {
                Type::Enum(e as u32)
            } else if let Some(t) = [Type::SendResult, Type::SendAck, Type::SendError].into_iter().find(|t| t.name() == n) {
                let taken = |name: &str| classes.iter().chain(actors).any(|c| c == name) || enums.iter().any(|e| e.name == name);
                if t == Type::SendResult && (taken("Ack") || taken("SendError")) {
                    return Err(Diagnostic::new(*pos, "E_UNSUPPORTED_TYPE", format!("{n} in a file that declares its own Ack or SendError")));
                }
                t
            } else if actors.iter().any(|a| a == n) {
                return Err(type_err(*pos, format!("'{n}' is an actor; its references have type ActorRef<{n}>")));
            } else {
                return Err(Diagnostic::new(*pos, "E_UNKNOWN_TYPE", format!("unknown type '{n}'")));
            }
        }
        Type::NamedRef(i) => {
            let (n, pos) = type_names.get(i as usize).ok_or_else(|| {
                Diagnostic::new(Pos::default(), "E_TYPE_INDEX",
                    format!("unrelocated or out-of-bounds named type index {i}"))
            })?;
            match actors.iter().position(|a| a == n) {
                Some(a) => Type::ActorRef(a as u32),
                None => return Err(type_err(*pos, format!("ActorRef<{n}> needs an actor type, and '{n}' is not one"))),
            }
        }
        t => t,
    })
}

fn isolation(pos: Pos, actor: &str, what: &str, name: &str) -> Diagnostic {
    Diagnostic::new(
        pos,
        "E_ISOLATION",
        format!(
            "actor '{actor}' cannot implicitly access {what} '{name}'; move the dependency to another source unit and import it explicitly"
        ),
    )
}

/// Field initializers run while the object is under construction: the Java
/// reference forbids calls there, and this compiler admits only constants.
fn fresh_nested_init(e: &Expr, expected: &str) -> bool {
    matches!(&e.kind, ExprKind::New(name, args) if name == expected &&
        (args.is_empty() || (expected == crate::array_slot_guest::INTERNAL
            && args.iter().all(crate::array_slot_guest::literal_int))))
}

fn const_init(e: &Expr) -> bool {
    match &e.kind {
        ExprKind::Int(_) | ExprKind::Bool(_) | ExprKind::Float(_) | ExprKind::Str(_) => true,
        ExprKind::Unary(_, a) => const_init(a),
        ExprKind::Binary(_, a, b) => const_init(a) && const_init(b),
        ExprKind::Ternary(c, a, b) => const_init(c) && const_init(a) && const_init(b),
        ExprKind::Member(base, _) => matches!(base.kind, ExprKind::Var(_)),
        _ => false,
    }
}

/// Validate locally decidable generator item/delegation types before the
/// deliberate guest-Wasm continuation gate. This is not full expression
/// inference: unresolved/compound expressions remain fail-closed until the
/// generator IR and ownership-aware checker are implemented.
fn precheck_generator_body(body: &[Stmt], funcs: &[Func]) -> R<()> {
    for stmt in body {
        match stmt {
            Stmt::Yield(expr, _) => {
                if matches!(&expr.kind, ExprKind::Bool(_) | ExprKind::Str(_) | ExprKind::Float(_)) {
                    return Err(Diagnostic::new(expr.pos, "E_TYPE",
                        "Generator<int> can only yield int items"));
                }
            }
            Stmt::YieldFrom(expr, _) => {
                match &expr.kind {
                    ExprKind::Int(_) | ExprKind::Bool(_) | ExprKind::Str(_) | ExprKind::Float(_) => {
                        return Err(Diagnostic::new(expr.pos, "E_TYPE",
                            "yield* requires a generator/iterator, not a scalar"));
                    }
                    ExprKind::Call(name, args) => {
                        if let Some(target) = funcs.iter().find(|f|
                            f.name == *name && f.params.len() == args.len())
                        {
                            if !target.is_generator || target.ret != Type::GeneratorInt {
                                return Err(Diagnostic::new(expr.pos, "E_TYPE",
                                    format!("yield* target '{name}' is not a Generator<int>")));
                            }
                        }
                    }
                    _ => {}
                }
            }
            Stmt::If { arms, otherwise, .. } => {
                for (_, branch) in arms {
                    precheck_generator_body(branch, funcs)?;
                }
                if let Some(branch) = otherwise {
                    precheck_generator_body(branch, funcs)?;
                }
            }
            Stmt::While { body, .. } | Stmt::Loop { body, .. }
            | Stmt::ForIn { body, .. } | Stmt::Block(body) => {
                precheck_generator_body(body, funcs)?;
            }
            Stmt::For { body, .. } => precheck_generator_body(body, funcs)?,
            Stmt::Match { arms, .. } => {
                for arm in arms {
                    precheck_generator_body(&arm.body, funcs)?;
                }
            }
            _ => {}
        }
    }
    Ok(())
}

/// The first executable for-in profile has no exception unwinder for
/// arbitrary user calls inside the loop. Restrict the body to effect-free
/// scalar expressions, local mutations, conditional control-flow, and early
/// return/break/continue. Checked arithmetic traps terminate the Wasm
/// instance, and no guest iterator is allowed to escape that instance.
fn generator_forin_scalar_expr(e: &Expr) -> bool {
    match &e.kind {
        ExprKind::Int(_) | ExprKind::Float(_) | ExprKind::Bool(_) |
        ExprKind::Str(_) | ExprKind::Var(_) => true,
        ExprKind::Unary(_, a) => generator_forin_scalar_expr(a),
        ExprKind::Binary(_, a, b) => generator_forin_scalar_expr(a)
            && generator_forin_scalar_expr(b),
        ExprKind::Ternary(a, b, c) => generator_forin_scalar_expr(a)
            && generator_forin_scalar_expr(b) && generator_forin_scalar_expr(c),
        _ => false,
    }
}

fn generator_forin_safe_body(body: &[Stmt]) -> bool {
    body.iter().all(|s| match s {
        Stmt::Bind { init, .. } | Stmt::Assign { value: init, .. } =>
            generator_forin_scalar_expr(init),
        Stmt::If { arms, otherwise, .. } =>
            arms.iter().all(|(cond, branch)|
                generator_forin_scalar_expr(cond) && generator_forin_safe_body(branch))
                && otherwise.as_ref().is_none_or(|b| generator_forin_safe_body(b)),
        Stmt::Block(b) => generator_forin_safe_body(b),
        Stmt::Return(Some(e), _) => generator_forin_scalar_expr(e),
        Stmt::Return(None, _) | Stmt::Break(_) | Stmt::Continue(_) => true,
        _ => false,
    })
}

/// Reject delegation cycles before code generation so an actor cannot
/// recursively allocate child frames without ever yielding an item.
/// The admitted graph is statically resolved and each frame has at most
/// one live delegated child; depth is bounded independently of wasm stacks.
fn validate_generator_graph(gens: &[TGenerator], p: &Program) -> R<()> {
    fn visit(node: usize, depth: u32, colors: &mut [u8],
             gens: &[TGenerator], p: &Program) -> R<()> {
        if colors[node] == 1 {
            return Err(Diagnostic::new(p.funcs[node].pos, "E_GENERATOR_CYCLE",
                "generator yield* delegation must be acyclic"));
        }
        if colors[node] == 2 { return Ok(()); }
        if depth > 64 {
            return Err(Diagnostic::new(p.funcs[node].pos, "E_NESTING",
                "generator delegation chain exceeds 64 frames"));
        }
        colors[node] = 1;
        if let Some(gen) = gens.iter().find(|g| g.function as usize == node) {
            for step in &gen.steps {
                if let TGenStep::Delegate { function, .. } = step {
                    visit(*function as usize, depth + 1, colors, gens, p)?;
                }
            }
        }
        colors[node] = 2;
        Ok(())
    }
    let mut colors = vec![0; p.funcs.len()];
    for g in gens {
        visit(g.function as usize, 1, &mut colors, gens, p)?;
    }
    Ok(())
}

/// Only one immutable int parameter and one mutable counter are admitted.
/// A C-style for must use i <= limit, i++, and yield i without side effects.
fn generator_count_loop(f: &Func, stmt: &Stmt) -> Option<i64> {
    if f.params.len() != 1 || f.params[0].ty != Type::Int { return None; }
    let Stmt::For { init: Some(init), cond: Some(cond),
                    update: Some(update), body, .. } = stmt else { return None; };
    let Stmt::Bind { kind: BindKind::Let, name, ty, init: initial, .. } =
        init.as_ref() else { return None; };
    if ty.is_some_and(|t| t != Type::Int) { return None; }
    let ExprKind::Int(Some(start)) = &initial.kind else { return None; };
    if *start > i64::MAX as u64 { return None; }
    let ExprKind::Binary(BinOp::Le, left, right) = &cond.kind else { return None; };
    if !matches!(&left.kind, ExprKind::Var(s) if s == name)
        || !matches!(&right.kind, ExprKind::Var(s) if s == &f.params[0].name) { return None; }
    let Stmt::Assign { name: update_name, value, .. } = update.as_ref() else { return None; };
    if update_name != name { return None; }
    let ExprKind::Binary(BinOp::Add, left, right) = &value.kind else { return None; };
    if !matches!(&left.kind, ExprKind::Var(s) if s == name)
        || !matches!(&right.kind, ExprKind::Int(Some(1))) { return None; }
    if body.len() != 1 || !matches!(&body[0],
        Stmt::Yield(Expr { kind: ExprKind::Var(s), .. }, _) if s == name) { return None; }
    Some(*start as i64)
}

/// Delegate arguments cannot evaluate arbitrary expressions or alias locals.
fn generator_arg(f: &Func, target: &Func, args: &[Expr]) -> Option<TGenArg> {
    match (target.params.as_slice(), args) {
        ([], []) => Some(TGenArg::None),
        ([p], [arg]) if p.ty == Type::Int => match &arg.kind {
            ExprKind::Int(Some(n)) if *n <= i64::MAX as u64 =>
                Some(TGenArg::Literal(*n as i64)),
            ExprKind::Var(name) if f.params.len() == 1
                && f.params[0].ty == Type::Int && *name == f.params[0].name =>
                Some(TGenArg::Parameter),
            _ => None,
        },
        _ => None,
    }
}

pub fn check(p: &Program) -> R<TProgram> {
    check_impl(p, false, false, false)
}

/// The ordinary checker plus one `TStmt::DebugSite` before each statement.
/// Acceptance, slots and every other statement are the same as `check`.
pub fn check_with_debug_sites(p: &Program) -> R<TProgram> {
    check_impl(p, false, false, true)
}

/// Candidate typed tree only; whole-tree native admission must follow.
/// Candidate typed tree only. The native backend must subsequently prove
/// the closed readonly stack-object profile before emitting any artifact.
/// Never select this candidate checker for ordinary browser or native code.
pub fn check_native_readonly_candidate(p: &Program) -> R<TProgram> {
    check_impl(p, true, false, false)
}

/// Candidate typed tree for the closed native scalar status/out provider only.
/// The native emitter must check the typed tree and lower arithmetic failures
/// to ordinary status returns. Never use for ordinary browser/native targets.
pub fn check_native_portable_provider_candidate(p: &Program) -> R<TProgram> {
    let deny = || Diagnostic::new(Pos::default(), "E_PORTABLE_PROVIDER", "closed scalar provider required");
    if !p.classes.is_empty() || !p.enums.is_empty() || !p.actors.is_empty()
        || p.actor_interface.is_some() || !p.type_names.is_empty() {
        return Err(deny());
    }
    let [f] = p.funcs.as_slice() else { return Err(deny()); };
    if f.name != "main" || f.is_generator || !f.params.is_empty() || f.ret != Type::Int {
        return Err(deny());
    }
    let [Stmt::Return(Some(e), _)] = f.body.as_slice() else { return Err(deny()); };
    fn closed(e: &Expr, depth: usize, budget: &mut usize) -> bool {
        *budget += 1;
        if depth > 32 || *budget > 256 { return false; }
        match &e.kind {
            ExprKind::Int(_) => true,
            ExprKind::Unary(UnOp::Neg | UnOp::Plus, inner) => closed(inner, depth + 1, budget),
            ExprKind::Binary(BinOp::Add | BinOp::Sub | BinOp::Mul | BinOp::DivTrunc, a, b) =>
                closed(a, depth + 1, budget) && closed(b, depth + 1, budget),
            _ => false,
        }
    }
    if !closed(e, 0, &mut 0) { return Err(deny()); }
    check_impl(p, false, true, false)
}
fn check_impl(p: &Program, native_readonly_candidate: bool, native_portable_provider_candidate: bool, debug_sites: bool) -> R<TProgram> {
    // Independently validate source and synthesized parameter metadata.
    // Inspect ASTs independently of parsing, including generated signatures.
    let params = p.funcs.iter().flat_map(|f| f.params.iter())
        .chain(p.classes.iter().flat_map(|c| c.ctor.iter().flat_map(|k| k.params.iter())))
        .chain(p.classes.iter().flat_map(|c| c.methods.iter().flat_map(|m| m.params.iter())))
        .chain(p.actors.iter().flat_map(|a| a.methods.iter().flat_map(|m| m.params.iter())))
        .chain(p.actor_interface.iter().flat_map(|a| a.methods.iter().flat_map(|m| m.params.iter())));
    for q in params {
        if q.exclusive && !q.mutable {
            return Err(Diagnostic::new(q.pos, "E_COPY_UNPROVEN", "exclusive formal must be mutable"));
        }
        if q.omittable {
            if q.mutable || q.exclusive || !matches!(q.ty, Type::OptionInt | Type::OptionResultIntStr) {
                return Err(Diagnostic::new(q.pos, "E_OMITTABLE_DEFAULT", "omission requires an immutable Option formal"));
            }
        }
    }
    // Keep exclusive declaration families isolated until typed overload
    // and omission selection support exclusive projected operands.
    let mut family_counts = BTreeMap::new();
    let mut arity_counts = BTreeMap::new();
    let mut presence_names = BTreeSet::new();
    for f in &p.funcs {
        *family_counts.entry(f.name.as_str()).or_insert(0usize) += 1;
        *arity_counts.entry((f.name.as_str(), f.params.len())).or_insert(0usize) += 1;
        if f.params.iter().any(|q| q.omittable) { presence_names.insert(f.name.as_str()); }
    }
    for f in &p.funcs {
        if f.params.iter().any(|q| q.exclusive)
            && (arity_counts[&(f.name.as_str(), f.params.len())] != 1
                || (family_counts[f.name.as_str()] > 1 && presence_names.contains(f.name.as_str()))) {
            return Err(Diagnostic::new(f.pos, "E_COPY_UNPROVEN",
                "exclusive call authority requires an unambiguous declaration"));
        }
    }
    // Validate the bounded CFG and integer-only suspension/lifetime profile
    // before registering signatures. Reject unsupported generator effects
    // before emission; never substitute eager iterator materialization.
    for f in &p.funcs {
        if f.is_generator {
            precheck_generator_body(&f.body, &p.funcs)?;
            // Build the exact bounded resume graph before the ABI-v2 gate.
            // It is a compiler IR only; no generator guest artifact is emitted.
            let plan = crate::generator_cfg::lower(&f.body)?;
            // Preflight the AST-visible slots. The final codegen must repeat
            // this check using all typed locals and hidden scratch slots.
            let declared_locals = plan.instructions.iter().filter(|op|
                matches!(op, crate::generator_cfg::Instruction::Evaluate(Stmt::Bind { .. }))
            ).count() as u32;
            let _frame = crate::generator_frame::GeneratorFrameLayout::new(
                f.params.len() as u32, declared_locals, plan.delegate_slots, f.pos
            )?;
            // Bounded single-int-parameter and live counter profile.
            let count_loops = f.body.iter().filter(|s| matches!(s, Stmt::For { .. })).count();
            let admitted = f.params.len() <= 1
                && f.params.iter().all(|p| p.ty == Type::Int)
                && count_loops <= 1 && plan.delegate_slots <= 1
                && f.body.iter().enumerate().all(|(i, stmt)| {
                    match stmt {
                        Stmt::Yield(Expr { kind: ExprKind::Int(Some(n)), .. }, _) =>
                            *n <= i64::MAX as u64,
                        Stmt::YieldFrom(Expr { kind: ExprKind::Call(name, args), .. }, _) =>
                            p.funcs.iter().any(|target| target.is_generator
                                && target.name == *name
                                && generator_arg(f, target, args).is_some()),
                        Stmt::For { .. } => generator_count_loop(f, stmt).is_some(),
                        Stmt::Return(None, _) => i + 1 == f.body.len(),
                        _ => false,
                    }
                });
            if !admitted && generator_lower::lower(f)?.is_none() {
                return Err(Diagnostic::new(f.pos, "E_UNSUPPORTED",
                    "generator source requires typed, owned continuation lowering not yet implemented"));
            }
        }
        if (!f.is_generator && f.ret == Type::GeneratorInt)
            || f.params.iter().any(|p| p.ty == Type::GeneratorInt) {
            return Err(Diagnostic::new(f.pos, "E_UNSUPPORTED_TYPE",
                "Generator<int> requires a compiled generator continuation"));
        }
    }
    for c in &p.classes {
        if c.methods.iter().any(|m| m.ret == Type::GeneratorInt
            || m.params.iter().any(|p| p.ty == Type::GeneratorInt))
            || c.ctor.as_ref().is_some_and(|ctor|
                ctor.params.iter().any(|p| p.ty == Type::GeneratorInt)) {
            return Err(Diagnostic::new(c.pos, "E_UNSUPPORTED_TYPE",
                "generator methods and parameters require a compiled iterator continuation"));
        }
    }
    for a in &p.actors {
        if a.methods.iter().any(|m| m.ret == Type::GeneratorInt
            || m.params.iter().any(|p| p.ty == Type::GeneratorInt)) {
            return Err(Diagnostic::new(a.pos, "E_UNSUPPORTED_TYPE",
                "actor generator methods require a compiled iterator continuation"));
        }
    }
    let tn = &p.type_names;
    // ---- one namespace for functions, classes, enums and actors
    let mut seen: BTreeMap<&str, Pos> = BTreeMap::new();
    let decl_names = p
        .classes
        .iter()
        .map(|c| (c.name.as_str(), c.pos, "class"))
        .chain(p.enums.iter().map(|e| (e.name.as_str(), e.pos, "enum")))
        .chain(p.actors.iter().map(|a| (a.name.as_str(), a.pos, "actor")));
    for (name, pos, kind) in decl_names {
        if matches!(
            name,
            "And" | "Or" | "Xor" | "stdio" | "ActorRef" | "ActorMail" | "int" | "bool" | "boolean"
        ) {
            return Err(Diagnostic::new(
                pos,
                "E_DUPLICATE",
                format!("'{name}' is a builtin and cannot be redefined"),
            ));
        }
        if seen.insert(name, pos).is_some() {
            return Err(Diagnostic::new(
                pos,
                "E_DUPLICATE",
                format!("duplicate type name '{name}' ({kind})"),
            ));
        }
    }
    for f in &p.funcs {
        if seen.contains_key(f.name.as_str()) {
            return Err(Diagnostic::new(
                f.pos,
                "E_DUPLICATE",
                format!("'{}' is already declared as a type", f.name),
            ));
        }
    }
    let class_names: Vec<String> = p.classes.iter().map(|c| c.name.clone()).collect();
    let actor_names: Vec<String> = p.actors.iter().map(|a| a.name.clone()).collect();
    let res = |t: Type| resolve(t, tn, &class_names, &p.enums, &actor_names);

    // ---- top-level signatures keep indices 0..funcs.len()
    let mut sigs: BTreeMap<(String, usize), (u32, Vec<Type>, Type)> = BTreeMap::new();
    let mut overloads: BTreeMap<(String, usize), Vec<(u32, Vec<Type>, Type)>> = BTreeMap::new();
    let mut names: BTreeMap<String, Vec<usize>> = BTreeMap::new();
    for (i, f) in p.funcs.iter().enumerate() {
        if reserved_top_level_function_name(&f.name) {
            return Err(Diagnostic::new(
                f.pos,
                "E_DUPLICATE",
                format!("'{}' is a builtin and cannot be redefined", f.name),
            ));
        }
        let key = (f.name.clone(), f.params.len());
        let params = f.params.iter().map(|q| res(q.ty)).collect::<R<Vec<_>>>()?;
        let ret = res(f.ret)?;
        if let Some(first) = sigs.get(&key) {
            // This bounded profile only admits exact, concrete Copy-like
            // caller types. Never select a generator or nominal owner by guess.
            let admitted = |t: Type| matches!(t, Type::Int | Type::Bool | Type::Float
                | Type::Str | Type::OptionInt | Type::OptionResultIntStr);
            let family = overloads.entry(key.clone()).or_insert_with(|| vec![first.clone()]);
            if f.name == "main" || f.is_generator || family.iter().any(|s| p.funcs[s.0 as usize].is_generator)
                || !params.iter().copied().all(admitted)
                || family.iter().any(|s| !s.1.iter().copied().all(admitted) || s.1 == params) {
                return Err(Diagnostic::new(f.pos, "E_DUPLICATE",
                    format!("function '{}' has duplicate or unsupported typed overload", f.name)));
            }
            family.push((i as u32, params, ret));
        } else {
            sigs.insert(key, (i as u32, params, ret));
            names.entry(f.name.clone()).or_default().push(f.params.len());
        }
    }

    // The full family is kept for any name with an omittable formal.
    // Do not let the legacy name/arity table bypass provenance lowering.
    if p.classes.iter().any(|c| c.ctor.as_ref().is_some_and(|k| k.params.iter().any(|q| q.omittable)) || c.methods.iter().any(|m| m.params.iter().any(|q| q.omittable)))
        || p.actors.iter().any(|a| a.methods.iter().any(|m| m.params.iter().any(|q| q.omittable))) {
        return Err(Diagnostic::new(Pos::default(), "E_UNSUPPORTED", "omittable method and constructor ABI is not implemented"));
    }
    let mut presence_families: BTreeMap<String, Vec<(u32, Vec<crate::call_presence_v2::Formal>, Type)>> = BTreeMap::new();
    for f in &p.funcs {
        if f.params.iter().any(|q| q.omittable) {
            if f.name == "main" || f.is_generator || f.params.len() + f.params.iter().filter(|q| q.omittable).count() > crate::parser::MAX_PARAMS {
                return Err(Diagnostic::new(f.pos, "E_UNSUPPORTED", "entrypoints, generators and over-budget hidden parameter frames cannot have omittable parameters in this slice"));
            }
            presence_families.entry(f.name.clone()).or_default();
        }
    }
    for (i, f) in p.funcs.iter().enumerate() {
        if let Some(family) = presence_families.get_mut(&f.name) {
            if f.is_generator || f.params.iter().any(|q| !matches!(q.ty, Type::Int | Type::Bool | Type::Float | Type::Str | Type::OptionInt | Type::OptionResultIntStr)) || f.params.iter().any(|q| q.omittable &&
                (q.mutable || !matches!(q.ty, Type::OptionInt | Type::OptionResultIntStr))) {
                return Err(Diagnostic::new(f.pos, "E_UNSUPPORTED", "unsupported omittable overload family"));
            }
            let formals = f.params.iter().map(|q| Ok(crate::call_presence_v2::Formal {
                ty: res(q.ty)?, omittable: q.omittable,
                none_default: false, omission_default: false,
            })).collect::<R<Vec<_>>>()?;
            family.push((i as u32, formals, res(f.ret)?));
        }
    }

    // ---- member function indices follow the top-level functions
    let mut next = p.funcs.len() as u32;
    let mut take = || {
        next += 1;
        next - 1
    };
    let methods_of = |owner: &str, ms: &[Method], fields: &[Field]| -> R<Vec<MethodInfo>> {
        let mut out: Vec<MethodInfo> = Vec::new();
        for m in ms {
            if out.iter().any(|o| o.name == m.name) || fields.iter().any(|f| f.name == m.name) {
                return Err(Diagnostic::new(
                    m.pos,
                    "E_DUPLICATE",
                    format!("'{owner}' already declares a member named '{}'", m.name),
                ));
            }
            out.push(MethodInfo {
                name: m.name.clone(),
                public: m.public,
                is_static: m.is_static,
                mutable_receiver: m.mutable_receiver,
                idx: 0,
                params: m.params.iter().map(|q| res(q.ty)).collect::<R<Vec<_>>>()?,
                ret: res(m.ret)?,
            });
        }
        Ok(out)
    };
    // Only fixed scalar storage with no constructor/methods is a closed
    // immutable leaf. A nominal reference or a fixed outer slot alone is
    // never proof of transitive immutability.
    // A method-bearing leaf is eligible only for an explicit, nonescaping
    // scalar setter profile. No calls, allocation, self escape, arbitrary RHS
    // effects, nested writes, or overriding generated copy hooks are admitted.
    let bounded_setters = |c: &ClassDecl| {
        c.methods.iter().all(|m| {
            m.mutable_receiver && !m.is_static && m.ret == Type::Void
                && m.name != "copy" && m.name != "copy_deep"
                && m.params.iter().all(|q| !q.mutable && !q.exclusive && q.name != "self"
                    && res(q.ty).is_ok_and(|t| matches!(t,
                        Type::Int | Type::Bool | Type::Float | Type::Str | Type::Enum(_))))
                && !m.body.is_empty()
                && m.body.iter().all(|stmt| matches!(stmt,
                    Stmt::FieldAssign { target, value, .. } if matches!(&target.kind, ExprKind::SelfRef)
                        && (matches!(&value.kind, ExprKind::Int(_) | ExprKind::Bool(_) | ExprKind::Float(_) | ExprKind::Str(_))
                            || matches!(&value.kind, ExprKind::Var(n) if m.params.iter().any(|q| &q.name == n)))))
        })
    };
    for c in &p.classes {
        if c.methods.iter().any(|m| m.mutable_receiver)
            && (c.ctor.is_some() || !bounded_setters(c)
                || !c.fields.iter().all(|f| !f.referent_mutable
                    && const_init(&f.init)
                    && res(f.ty).is_ok_and(|t| matches!(t,
                        Type::Int | Type::Bool | Type::Float | Type::Str | Type::Enum(_))))) {
            return Err(Diagnostic::new(c.pos, "E_COPY_UNPROVEN",
                "mutable method requires a closed scalar leaf with nonescaping explicit setters"));
        }
    }
    let mut closed_copy_trees: Vec<bool> = p.classes.iter().map(|c| {
        c.ctor.is_none() && bounded_setters(c) && c.fields.iter().all(|f|
            !f.referent_mutable && const_init(&f.init)
                && res(f.ty).is_ok_and(|t| matches!(t,
                    Type::Int | Type::Bool | Type::Float | Type::Str | Type::Enum(_))))
    }).collect();
    // Closed fresh-only tree witness, at most three object levels and
    // 64 objects per root. No reference injection or cyclic constructors.
    let mut sizes: Vec<usize> = closed_copy_trees.iter().map(|ok| usize::from(*ok)).collect();
    for _ in 0..2 {
        let prior = sizes.clone();
        for (ci, c) in p.classes.iter().enumerate() {
            if prior[ci] != 0 || c.ctor.is_some() || !c.methods.is_empty() { continue; }
            let mut size = 1usize;
            let valid = c.fields.iter().all(|f| match res(f.ty) {
                Ok(Type::Int | Type::Bool | Type::Float | Type::Str | Type::Enum(_)) =>
                    !f.referent_mutable && const_init(&f.init),
                Ok(Type::Class(child)) if (f.referent_mutable || f.fixed_val) && prior[child as usize] != 0 => {
                    size = size.saturating_add(prior[child as usize]);
                    fresh_nested_init(&f.init, &class_names[child as usize])
                }
                _ => false,
            });
            if valid && size <= 64 { sizes[ci] = size; }
        }
    }
    for (ci, size) in sizes.iter().enumerate() { closed_copy_trees[ci] = *size != 0; }
    let immutable_leaves: Vec<bool> = p.classes.iter().map(|c| {
        c.ctor.is_none() && c.methods.is_empty() && c.fields.iter().all(|f|
            f.mode == FieldMode::Final && !f.referent_mutable && const_init(&f.init)
                && res(f.ty).is_ok_and(|t| matches!(t,
                    Type::Int | Type::Bool | Type::Float | Type::Str | Type::Enum(_))))
    }).collect();
    let fields_of = |owner: &str, fs: &[Field], actor: bool, global_base: u32| -> R<Vec<FieldInfo>> {
        let mut out: Vec<FieldInfo> = Vec::new();
        for (i, f) in fs.iter().enumerate() {
            if out.iter().any(|o| o.name == f.name) {
                return Err(Diagnostic::new(
                    f.pos,
                    "E_DUPLICATE",
                    format!("'{owner}' already declares a field named '{}'", f.name),
                ));
            }
            let ty = res(f.ty)?;
            let ok = match ty {
                Type::Int | Type::Bool => true,
                Type::Float | Type::Str | Type::Enum(_) => !actor,
                Type::Class(ci) => !actor && ((!f.referent_mutable && immutable_leaves[ci as usize]) || ((f.referent_mutable || f.fixed_val) && closed_copy_trees[ci as usize]))
                    && fresh_nested_init(&f.init, &class_names[ci as usize]),
                _ => false,
            };
            if !ok {
                return Err(Diagnostic::new(
                    f.pos,
                    "E_UNSUPPORTED_TYPE",
                    format!(
                        "field '{owner}.{}' has type {}; {} fields may be int or bool{} in the browser compiler",
                        f.name,
                        tn_plain(ty, tn, &class_names, &p.enums, &actor_names),
                        if actor { "actor" } else { "class" },
                        if actor { "" } else { ", float, string or an enum" }
                    ),
                ));
            }
            out.push(FieldInfo {
                name: f.name.clone(),
                ty,
                public: f.public,
                mode: f.mode,
                referent_mutable: f.referent_mutable,
                fixed_val: f.fixed_val,
                slot: if actor { global_base + i as u32 } else { i as u32 * FIELD_BYTES },
            });
        }
        Ok(out)
    };

    let mut classes = Vec::new();
    for (ci, c) in p.classes.iter().enumerate() {
        let fields = fields_of(&c.name, &c.fields, false, 0)?;
        if fields.iter().any(|f| matches!(f.ty, Type::Class(child) if f.referent_mutable || (f.fixed_val && !immutable_leaves[child as usize])))
            && !closed_copy_trees[ci] {
            return Err(Diagnostic::new(c.pos, "E_COPY_UNPROVEN", "mutable nested root requires a bounded fresh-only tree"));
        }
        let mut methods = methods_of(&c.name, &c.methods, &c.fields)?;
        let new_idx = take();
        // fields_of has already proved this closed class layout contains
        // only immutable scalar representations. Custom methods cannot
        // grant either generated capability.
        // Native readonly candidates admit only stack-owned integer-field objects.
        // Do not synthesize heap-backed copier functions in this restricted profile.
        // Explicit copy/copy_deep still require a checked capability and are rejected.
        let shallow_idx = (!native_readonly_candidate && !methods.iter().any(|m| m.name == "copy")).then(&mut take);
        let deep_idx = (!native_readonly_candidate && !methods.iter().any(|m| m.name == "copy_deep")).then(&mut take);
        let ctor_idx = c.ctor.as_ref().map(|_| take());
        for m in &mut methods {
            m.idx = take();
        }
        let ctor_params = match &c.ctor {
            Some(k) => k.params.iter().map(|q| res(q.ty)).collect::<R<Vec<_>>>()?,
            None if c.name == crate::array_slot_guest::INTERNAL => vec![Type::Int; c.fields.len()],
            None => Vec::new(),
        };
        classes.push(ClassInfo {
            name: c.name.clone(),
            immutable_leaf: immutable_leaves[ci],
            closed_copy_tree: closed_copy_trees[ci],
            fields,
            methods,
            new_idx,
            shallow_idx,
            deep_idx,
            ctor_idx,
            ctor_params,
        });
    }
    let mut actors = Vec::new();
    let mut globals = Vec::new();
    for a in &p.actors {
        let fields = fields_of(&a.name, &a.fields, true, globals.len() as u32)?;
        globals.extend(fields.iter().map(|f| f.ty));
        let mut methods = methods_of(&a.name, &a.methods, &a.fields)?;
        if let Some(m) = a.methods.iter().find(|m| m.name == "receive") {
            return Err(Diagnostic::new(
                m.pos,
                "E_TYPE",
                format!("actor mailbox handler '{}.receive' parameter must be ActorMail<T>", a.name),
            ));
        }
        let receive_idx = a.receive.as_ref().map(|_| take());
        let start_idx = a.start.as_ref().map(|_| take());
        for m in &mut methods {
            m.idx = take();
        }
        let payload = match &a.receive {
            Some(r) => {
                let t = res(r.payload)?;
                if !matches!(t, Type::Int | Type::Bool) {
                    return Err(Diagnostic::new(
                        r.pos,
                        "E_UNSUPPORTED_TYPE",
                        format!(
                            "ActorMail<{}> is not supported by the browser compiler yet; mail payloads may be int or bool",
                            tn_plain(t, tn, &class_names, &p.enums, &actor_names)
                        ),
                    ));
                }
                t
            }
            None => Type::Void,
        };
        // Defense in depth: annotation/lowering passes must not be able to
        // erase or alter an inbound contract after the parser checked it.
        // A missing handler is never a valid receives T implementation.
        if let Some(header) = a.receives {
            let declared = res(header)?;
            if a.receive.is_none() || declared != payload {
                return Err(Diagnostic::new(a.pos, "E_ACTOR_RECEIVES",
                    "actor receives contract disagrees with its concrete ActorMail<T> handler"));
            }
        }
        if let Some(declared) = a.sends {
            // Defense in depth: a forged/lowered AST must not introduce
            // Payload(void), even though the parser rejects "sends void".
            if let ActorSendEffect::Payload(payload_type) = declared {
                if res(payload_type)? == Type::Void {
                    return Err(Diagnostic::new(a.pos, "E_ACTOR_SEND_CONTRACT",
                        "an actor's outbound DATA payload may not be void"));
                }
            }
        }
        actors.push(ActorInfo {
            name: a.name.clone(),
            fields,
            methods,
            receive_idx,
            start_idx,
            payload,
            values: a.start.as_ref().map_or(Vec::new(), |s| s.values.clone()),
        });
    }
    let total = next as usize;

    // The bounded call-loan slice deliberately requires a single class
    // formal, void result, no calls/transfer and literal scalar writes.
    // Preserve the legacy suffix-mut consuming ABI; prefix mut never falls
    // back to it. Broader effects/profile migration remain unadmitted.
    let mut exclusive_mutators = BTreeSet::new();
    for (declaration_id, f) in p.funcs.iter().enumerate() {
        if !f.params.iter().any(|q| q.exclusive) { continue; }
        let valid = f.params.len() == 1 && f.params[0].exclusive && !f.is_generator && res(f.ret)? == Type::Void
            && matches!(res(f.params[0].ty)?, Type::Class(ci) if classes[ci as usize].closed_copy_tree
                && classes[ci as usize].fields.iter().all(|field| matches!(field.ty, Type::Int | Type::Bool | Type::Float | Type::Str | Type::Enum(_))))
            && !f.body.is_empty() && f.body.iter().all(|stmt| matches!(stmt,
                Stmt::FieldAssign { target, value, .. } if matches!(&target.kind, ExprKind::Var(n) if n == &f.params[0].name)
                    && matches!(&value.kind, ExprKind::Int(_) | ExprKind::Bool(_) | ExprKind::Float(_) | ExprKind::Str(_))));
        if !valid {
            return Err(Diagnostic::new(f.pos, "E_COPY_UNPROVEN", "exclusive formal requires a closed single-leaf synchronous scalar mutator"));
        }
        exclusive_mutators.insert(declaration_id as u32);
    }
    for c in &p.classes {
        if c.ctor.as_ref().is_some_and(|k| k.params.iter().any(|q| q.exclusive)) ||
            c.methods.iter().any(|m| m.params.iter().any(|q| q.exclusive)) {
            return Err(Diagnostic::new(c.pos, "E_COPY_UNPROVEN", "exclusive formal on methods/constructors is not admitted"));
        }
    }
    for a in &p.actors {
        if a.methods.iter().any(|m| m.params.iter().any(|q| q.exclusive)) {
            return Err(Diagnostic::new(a.pos, "E_COPY_UNPROVEN", "exclusive actor formal is not admitted"));
        }
    }
    let g = Globals {
        sigs,
        overloads,
        presence_families,
        names,
        exclusive_mutators,
        classes,
        enums: &p.enums,
        actors,
        type_names: tn,
        native_readonly_candidate,
        native_portable_provider_candidate,
        debug_sites,
    };

    let nested_root_type = |t: Type| matches!(t, Type::Class(ci)
        if g.classes[ci as usize].fields.iter().any(|f| matches!(f.ty, Type::Class(child)
            if f.referent_mutable || (f.fixed_val && !g.classes[child as usize].immutable_leaf))));
    for f in &p.funcs {
        if nested_root_type(res(f.ret)?) || f.params.iter().any(|q| res(q.ty).is_ok_and(nested_root_type)) {
            return Err(Diagnostic::new(f.pos, "E_COPY_UNPROVEN", "mutable nested roots cannot cross callable boundaries"));
        }
    }
    for c in &g.classes {
        if c.ctor_params.iter().copied().any(nested_root_type) ||
            c.methods.iter().any(|m| nested_root_type(m.ret) || m.params.iter().copied().any(nested_root_type)) {
            return Err(Diagnostic::new(Pos::default(), "E_COPY_UNPROVEN", "mutable nested roots cannot cross class callable boundaries"));
        }
    }
    for a in &g.actors {
        if a.methods.iter().any(|m| nested_root_type(m.ret) || m.params.iter().copied().any(nested_root_type)) {
            return Err(Diagnostic::new(Pos::default(), "E_COPY_UNPROVEN", "mutable nested roots cannot cross actor callable boundaries"));
        }
    }

    let main = match g.sigs.get(&("main".to_string(), 0)) {
        Some((i, _, ret)) => {
            if !matches!(ret, Type::Int | Type::Void) {
                return Err(Diagnostic::new(
                    p.funcs[*i as usize].pos,
                    "E_ENTRY",
                    "main() must return int or void",
                ));
            }
            *i
        }
        None => {
            let pos = p
                .funcs
                .iter()
                .find(|f| f.name == "main")
                .map(|f| f.pos)
                .unwrap_or(Pos { line: 1, col: 1 });
            return Err(Diagnostic::new(
                pos,
                "E_ENTRY",
                "executable source requires a zero-argument main() entrypoint",
            ));
        }
    };

    let mut imports = Vec::new();
    let mut data = Vec::new();
    let mut funcs: Vec<Option<TFunc>> = (0..total).map(|_| None).collect();

    // ---- top-level functions
    let mut generators = Vec::new();
    for (i, f) in p.funcs.iter().enumerate() {
        let params = f.params.iter().map(|q| res(q.ty)).collect::<R<Vec<_>>>()?;
        let ret = res(f.ret)?;
        if f.is_generator {
            if let Some(mut plan) = generator_lower::lower(f)? {
                plan.function = i as u32;
                generators.push(plan);
                funcs[i] = Some(TFunc {
                    name: f.name.clone(), params, ret,
                    locals: Vec::new(), body: Vec::new(),
                });
                continue;
            }
            // Original bounded CountTo/direct yield* fallback.
            let steps = f.body.iter().filter_map(|stmt| match stmt {
                Stmt::Yield(Expr { kind: ExprKind::Int(Some(n)), .. }, _) =>
                    Some(TGenStep::Yield(TE {
                        e: TExpr::I64(*n as i64), ty: Type::Int
                    })),
                Stmt::YieldFrom(Expr { kind: ExprKind::Call(name, args), .. }, _) => {
                    let target = p.funcs.iter().find(|target| target.is_generator
                        && target.name == *name && target.params.len() == args.len())
                        .expect("source validated before declaration lowering");
                    let arg = generator_arg(f, target, args)
                        .expect("argument validated before declaration lowering");
                    let idx = g.sigs.get(&(name.clone(), args.len()))
                        .expect("declared generator target").0;
                    Some(TGenStep::Delegate { function: idx, arg })
                }
                Stmt::For { .. } => Some(TGenStep::CountTo {
                    start: generator_count_loop(f, stmt).expect("verified counter loop")
                }),
                _ => None,
            }).collect();
            generators.push(TGenerator { function: i as u32, steps, locals: 0, live_after: Vec::new() });
            funcs[i] = Some(TFunc {
                name: f.name.clone(), params, ret,
                locals: Vec::new(), body: Vec::new(),
            });
            continue;
        }
        let mut named: Vec<(&str, Type, bool)> = f
            .params
            .iter()
            .zip(&params)
            .map(|(q, t)| (q.name.as_str(), *t, q.mutable))
            .collect();
        let hidden_names = f.params.iter().enumerate().filter(|(_, q)| q.omittable)
            .map(|(i, _)| format!("\0omitted:{i}")).collect::<Vec<_>>();
        named.extend(hidden_names.iter().map(|n| (n.as_str(), Type::Bool, false)));
        let body = body_check(
            &g,
            Owner::TopLevel,
            Some(i as u32),
            &named,
            None,
            ret,
            &f.body,
            &f.name,
            f.pos,
            &mut imports,
            &mut data,
        )?;
        funcs[i] = Some(TFunc {
            name: f.name.clone(),
            params: named.iter().map(|n| n.1).collect(),
            ret,
            locals: body.1,
            body: body.0,
        });
    }

    // ---- classes: P.new, P.constructor, methods
    for (ci, c) in p.classes.iter().enumerate() {
        let info = &g.classes[ci];
        let me = Type::Class(ci as u32);
        // The browser factory may omit default stores only after proving every path.
        // Native candidates receive a separate typed proof in the closed emitter.
        if !native_readonly_candidate && c.fields.iter().any(|f| f.mode == FieldMode::DeferredFinal) {
            let ctor = c.ctor.as_ref().ok_or_else(|| Diagnostic::new(c.pos, "E_FIELD_INIT",
                "deferred final fields require a constructor"))?;
            if c.fields.len() > 32 || !c.methods.is_empty() || ctor.params.len() > 8
                || c.fields.iter().any(|f| f.mode != FieldMode::DeferredFinal || f.ty != Type::Int)
                || ctor.params.iter().any(|p| p.ty != Type::Int || p.mutable || p.omittable || p.exclusive) {
                return Err(Diagnostic::new(c.pos, "E_FIELD_INIT",
                    "deferred browser construction requires only final integer fields and integer parameters"));
            }
            let fields = c.fields.iter().map(|f| (f.name.clone(), f.ty)).collect::<Vec<_>>();
            crate::parser::Parser::prove_struct_constructor(&fields, &ctor.params, &ctor.body, ctor.pos)
                .map_err(|e| Diagnostic::new(e.pos, "E_FIELD_INIT", e.message.replace("struct field", "class field")))?;
        }
        let mut field_inits = Vec::new();
        for (f, fi) in c.fields.iter().zip(&info.fields) {
            if f.mode == FieldMode::DeferredFinal {
                if fi.ty != Type::Int || c.ctor.is_none() {
                    return Err(Diagnostic::new(f.pos, "E_FIELD_INIT", "final field requires a checked constructor"));
                }
                continue; // Deferred fields have no default store.
            }
            let v = field_init(&g, f, fi.ty, &c.name, false, &mut imports, &mut data)?;
            field_inits.push((fi.slot, fi.ty, v));
        }
        if let (Some(k), Some(kidx)) = (&c.ctor, info.ctor_idx) {
            let mut named = vec![("self", me, false)];
            named.extend(
                k.params
                    .iter()
                    .zip(&info.ctor_params)
                    .map(|(q, t)| (q.name.as_str(), *t, q.mutable)),
            );
            let owner = Owner::Class {
                c: ci as u32,
                ctor: true,
                is_static: false,
            };
            let body = body_check(
                &g,
                owner,
                None,
                &named,
                None,
                Type::Void,
                &k.body,
                "constructor",
                k.pos,
                &mut imports,
                &mut data,
            )?;
            let mut params = vec![me];
            params.extend(info.ctor_params.iter().copied());
            funcs[kidx as usize] = Some(TFunc {
                name: format!("{}.constructor", c.name),
                params,
                ret: Type::Void,
                locals: body.1,
                body: body.0,
            });
        }
        // P.new(args): allocate, run field initializers, run the constructor
        let n = info.ctor_params.len() as u32;
        let obj = TE {
            e: TExpr::Local(n),
            ty: me,
        };
        let mut body = vec![TStmt::Set(
            n,
            TE {
                e: TExpr::Alloc((info.fields.len() as u32 * FIELD_BYTES).max(FIELD_BYTES)),
                ty: me,
            },
        )];
        for (i, (offset, ty, v)) in field_inits.into_iter().enumerate() {
            let v = if c.name == crate::array_slot_guest::INTERNAL {
                TE { e: TExpr::Local(i as u32), ty: Type::Int }
            } else { v };
            body.push(TStmt::FieldSet {
                obj: obj.clone(),
                offset,
                ty,
                value: v,
            });
        }
        if let Some(kidx) = info.ctor_idx {
            let mut args = vec![obj.clone()];
            args.extend(info.ctor_params.iter().enumerate().map(|(i, t)| TE {
                e: TExpr::Local(i as u32),
                ty: *t,
            }));
            body.push(TStmt::Expr(TE {
                e: TExpr::Call(kidx, args),
                ty: Type::Void,
            }));
        }
        body.push(TStmt::Return(Some(obj)));
        funcs[info.new_idx as usize] = Some(TFunc {
            name: format!("{}.new", c.name),
            params: info.ctor_params.clone(),
            ret: me,
            locals: vec![me],
            body,
        });
        // Private compiler-issued functions, not source-callable methods.
        // Both flat witnesses allocate a fresh root and load/store each
        // scalar field exactly once; neither invokes constructors.
        for (mode, index) in [("shallow", info.shallow_idx), ("deep", info.deep_idx)] {
            let Some(index) = index else { continue; };
            let source = TE { e: TExpr::Local(0), ty: me };
            let target = TE { e: TExpr::Local(1), ty: me };
            let mut body = vec![TStmt::Set(1, TE {
                e: TExpr::Alloc((info.fields.len() as u32 * FIELD_BYTES).max(FIELD_BYTES)), ty: me,
            })];
            for f in &info.fields {
                let mut value = TE { e: TExpr::FieldGet { obj: Box::new(source.clone()), offset: f.slot }, ty: f.ty };
                if mode == "deep" {
                    if let Type::Class(child) = f.ty {
                        if f.referent_mutable || (f.fixed_val && !g.classes[child as usize].immutable_leaf) {
                            let idx = g.classes[child as usize].deep_idx.ok_or_else(||
                                Diagnostic::new(c.pos, "E_COPY_AOT_WITNESS", "missing mutable leaf copier"))?;
                            value = TE { e: TExpr::Call(idx, vec![value]), ty: f.ty };
                        }
                    }
                }
                body.push(TStmt::FieldSet {
                    obj: target.clone(), offset: f.slot, ty: f.ty, value,
                });
            }
            body.push(TStmt::Return(Some(target)));
            funcs[index as usize] = Some(TFunc {
                name: format!("{}.$copy_{mode}", c.name), params: vec![me],
                ret: me, locals: vec![me], body,
            });
        }
        for (m, mi) in c.methods.iter().zip(&info.methods) {
            let owner = Owner::Class {
                c: ci as u32,
                ctor: false,
                is_static: m.is_static,
            };
            let mut named = Vec::new();
            if !m.is_static {
                named.push(("self", me, mi.mutable_receiver));
            }
            named.extend(m.params.iter().zip(&mi.params).map(|(q, t)| (q.name.as_str(), *t, q.mutable)));
            let label = format!("{}.{}", c.name, m.name);
            let body = body_check(&g, owner, None, &named, None, mi.ret, &m.body, &label, m.pos, &mut imports, &mut data)?;
            funcs[mi.idx as usize] = Some(TFunc {
                name: label,
                params: named.iter().map(|x| x.1).collect(),
                ret: mi.ret,
                locals: body.1,
                body: body.0,
            });
        }
    }

    // ---- actors: state initializers, receive, methods
    let mut tactors = Vec::new();
    for (ai, a) in p.actors.iter().enumerate() {
        let info = &g.actors[ai];
        let owner = Owner::Actor { a: ai as u32 };
        let mut inits = Vec::new();
        for (f, fi) in a.fields.iter().zip(&info.fields) {
            inits.push((fi.slot, field_init(&g, f, fi.ty, &a.name, true, &mut imports, &mut data)?));
        }
        if let (Some(r), Some(ridx)) = (&a.receive, info.receive_idx) {
            let label = format!("{}.receive", a.name);
            let named = [("$value", Type::Int, false), ("$sequence", Type::Int, false)];
            let body = body_check(
                &g,
                owner,
                None,
                &named,
                Some((r.mail.as_str(), info.payload)),
                Type::Void,
                &r.body,
                &label,
                r.pos,
                &mut imports,
                &mut data,
            )?;
            funcs[ridx as usize] = Some(TFunc {
                name: label,
                params: vec![Type::Int, Type::Int],
                ret: Type::Void,
                locals: body.1,
                body: body.0,
            });
        }
        if let (Some(s), Some(sidx)) = (&a.start, info.start_idx) {
            let label = format!("{}.on_start", a.name);
            let named = vec![("$start", Type::Int, false); s.values.len()];
            let (body, locals) = body_check(&g, owner, None, &named, s.data.as_deref().map(|d| (d, Type::Void)),
                Type::Void, &s.body, &label, s.pos, &mut imports, &mut data)?;
            StartCheck { actor: info, pos: s.pos }.run(&body)?;
            if !s.values.is_empty() {
                imports.push(Import::ActorInitGet);
            }
            funcs[sidx as usize] = Some(TFunc {
                name: label,
                params: vec![Type::Int; s.values.len()],
                ret: Type::Void,
                locals,
                body,
            });
        }
        for (m, mi) in a.methods.iter().zip(&info.methods) {
            for (q, t) in m.params.iter().zip(&mi.params).map(|(q, t)| (q, *t)).chain(std::iter::once((
                &Param {
                    omittable: false,
                    name: String::new(),
                    ty: mi.ret,
                    mutable: false,
                    exclusive: false,
                    pos: m.pos,
                },
                mi.ret,
            ))) {
                actor_type_ok(&g, &a.name, t, q.pos)?;
            }
            let named: Vec<(&str, Type, bool)> = m
                .params
                .iter()
                .zip(&mi.params)
                .map(|(q, t)| (q.name.as_str(), *t, q.mutable))
                .collect();
            let label = format!("{}.{}", a.name, m.name);
            let body = body_check(&g, owner, None, &named, None, mi.ret, &m.body, &label, m.pos, &mut imports, &mut data)?;
            funcs[mi.idx as usize] = Some(TFunc {
                name: label,
                params: mi.params.clone(),
                ret: mi.ret,
                locals: body.1,
                body: body.0,
            });
        }
        tactors.push(TActor {
            name: a.name.clone(),
            inits,
            receive: info.receive_idx,
            start: a.start.as_ref().zip(info.start_idx)
                .map(|(s, func)| TStart { func, values: s.values.len() as u32 }),
        });
    }

    validate_generator_graph(&generators, p)?;
    imports.sort();
    imports.dedup();
    let funcs: Vec<TFunc> = funcs.into_iter().map(|f| f.expect("every function index is defined")).collect();
    // Typed IR audit, not lexical inspection: traverse every reachable call
    // edge from each actor's handler and methods. CONTROL messages do not
    // inhabit the application Send node. No recipient cardinality is implied.
    // The same byte-pinned, independently unit-tested DATA graph closure is
    // used in both frontends. Caller metadata is type-checked before this point.
    let send_graph: Vec<EffectNode<Type>> = funcs.iter().map(|f| {
        let sends = std::cell::RefCell::new(Vec::<Type>::new());
        let calls = std::cell::RefCell::new(Vec::<u32>::new());
        let _ = any_in_stmts(&f.body, &|node| {
            match &node.e {
                TExpr::Send { value, .. } => sends.borrow_mut().push(value.ty),
                TExpr::Call(index, _) => calls.borrow_mut().push(*index),
                _ => {}
            }
            false
        });
        EffectNode { sends: sends.into_inner(), calls: calls.into_inner() }
    }).collect();
    for (actor_index, actor) in p.actors.iter().enumerate() {
        let Some(clause) = actor.sends else { continue };
        // None is an *explicit* Never, not an omitted declaration.
        let allowed: Option<Type> = match clause {
            ActorSendEffect::Never => None,
            ActorSendEffect::Payload(message_type) => Some(res(message_type)?),
        };
        let info = &g.actors[actor_index];
        let mut roots = Vec::<u32>::new();
        if let Some(entry) = info.receive_idx { roots.push(entry); }
        roots.extend(info.methods.iter().map(|m| m.idx));
        // Field expressions and their reachable helpers belong to this same
        // outbound effect. A post-lowering initializer must not bypass it.
        let mut initializers = Vec::<EffectNode<Type>>::new();
        for (_, init) in &tactors[actor_index].inits {
            let sends = std::cell::RefCell::new(Vec::<Type>::new());
            let calls = std::cell::RefCell::new(Vec::<u32>::new());
            let _ = any_in(init, &|node| {
                match &node.e {
                    TExpr::Send { value, .. } => sends.borrow_mut().push(value.ty),
                    TExpr::Call(index, _) => calls.borrow_mut().push(*index),
                    _ => {}
                }
                false
            });
            initializers.push(EffectNode {
                sends: sends.into_inner(), calls: calls.into_inner(),
            });
        }
        audit_effect(allowed, &send_graph, &roots, &initializers)
            .map_err(|e| Diagnostic::new(actor.pos, "E_ACTOR_SEND_CONTRACT",
                format!("actor '{}' has an invalid transitive DATA send effect: {e:?}",
                    actor.name)))?;
    }
    let strings = funcs
        .iter()
        .any(|f| f.params.contains(&Type::Str) || f.ret == Type::Str || f.locals.contains(&Type::Str) || any_in_stmts(&f.body, &uses_str))
        || tactors.iter().any(|a| a.inits.iter().any(|(_, e)| any_in(e, &uses_str)));
    let concat = funcs.iter().any(|f| any_in_stmts(&f.body, &uses_concat));
    // Even uncalled match-only functions emit tag and payload loads.
    // The module's memory must not depend on a call constructing an ADT.
    let adt_memory_access = funcs.iter().any(|f| any_in_stmts(&f.body,
        &|e| matches!(e.e, TExpr::AdtNew { .. } | TExpr::AdtIs { .. }
            | TExpr::AdtPayload(_) | TExpr::AdtPropagate { .. } | TExpr::Trap { .. })));
    let guest_eh = funcs.iter().any(|f| guest_eh_in_stmts(&f.body)
        || any_in_stmts(&f.body, &|e| matches!(e.e, TExpr::Trap { .. })));
    Ok(TProgram {
        funcs,
        main,
        imports,
        data,
        heap: !p.classes.is_empty() || concat || adt_memory_access || !generators.is_empty(),
        generators,
        globals,
        actors: tactors,
        strings,
        guest_eh,
    })
}

fn tn_plain(t: Type, tn: &[(String, Pos)], classes: &[String], enums: &[EnumDecl], actors: &[String]) -> String {
    match t {
        Type::Class(i) => classes[i as usize].clone(),
        Type::Enum(i) => enums[i as usize].name.clone(),
        Type::ActorRef(i) => format!("ActorRef<{}>", actors[i as usize]),
        Type::Named(i) | Type::NamedRef(i) => tn[i as usize].0.clone(),
        t => t.name().to_string(),
    }
}

/// Actors are isolated from sibling classes and enums. An actor may name a
/// sibling actor, as in the Java reference: starting and messaging one shares
/// no state.
fn actor_type_ok(g: &Globals, actor: &str, t: Type, pos: Pos) -> R<()> {
    match t {
        Type::Class(i) => Err(isolation(pos, actor, "sibling class", &g.classes[i as usize].name)),
        Type::Enum(i) => Err(isolation(pos, actor, "sibling enum", &g.enums[i as usize].name)),
        _ => Ok(()),
    }
}

fn field_init(g: &Globals, f: &Field, ty: Type, owner: &str, actor: bool, imports: &mut Vec<Import>, data: &mut Vec<u8>) -> R<TE> {
    if let Type::Class(ci) = ty {
        let info = &g.classes[ci as usize];
        if !actor && ((!f.referent_mutable && info.immutable_leaf) || ((f.referent_mutable || f.fixed_val) && info.closed_copy_tree)) && fresh_nested_init(&f.init, &info.name) {
            let ExprKind::New(_, args) = &f.init.kind else { unreachable!() };
            if args.len() != info.ctor_params.len() {
                return Err(Diagnostic::new(f.init.pos, "E_COPY_UNPROVEN", "fresh field factory arity mismatch"));
            }
            let mut cx = FnCx::new(g, Owner::FieldInit { actor }, Type::Void, imports, data);
            let values = cx.args(&info.name, args, &info.ctor_params)?;
            return Ok(TE { e: TExpr::Call(info.new_idx, values), ty });
        }
        return Err(Diagnostic::new(f.init.pos, "E_COPY_UNPROVEN", "nested field requires a fresh immutable leaf"));
    }
    if !const_init(&f.init) {
        return Err(Diagnostic::new(
            f.init.pos,
            "E_UNSUPPORTED",
            format!(
                "field initializer '{owner}.{}' must be a constant expression; initialize computed values in the constructor",
                f.name
            ),
        ));
    }
    let mut cx = FnCx::new(g, Owner::FieldInit { actor }, Type::Void, imports, data);
    let v = cx.value(&f.init)?;
    if v.ty != ty {
        return Err(type_err(
            f.init.pos,
            format!(
                "field '{owner}.{}' has type {} but its initializer has type {}",
                f.name,
                g.tn(ty),
                g.tn(v.ty)
            ),
        ));
    }
    Ok(v)
}

/// Check one callable body. `named` are the wasm parameters in order.
#[allow(clippy::too_many_arguments)]
fn body_check(
    g: &Globals,
    owner: Owner,
    declaration_id: Option<u32>,
    named: &[(&str, Type, bool)],
    mail: Option<(&str, Type)>,
    ret: Type,
    body: &[Stmt],
    label: &str,
    pos: Pos,
    imports: &mut Vec<Import>,
    data: &mut Vec<u8>,
) -> R<(Vec<TStmt>, Vec<Type>)> {
    let mut cx = FnCx::new(g, owner, ret, imports, data);
    cx.mutable_method_receiver = matches!(owner, Owner::Class { ctor: false, is_static: false, .. })
        && named.first().is_some_and(|(name, _, mutable)| *name == "self" && *mutable);
    cx.nparams = named.len() as u32;
    if let Some((mail_name, payload)) = mail {
        cx.scopes[0].push(Local {
            name: mail_name.to_string(),
            slot: 0,
            ty: Type::Int,
            mutable: false,
            mail: Some(payload),
            state: false,
        });
    } else {
        for (i, (n, t, m)) in named.iter().enumerate() {
            cx.scopes[0].push(Local {
                name: n.to_string(),
                slot: i as u32,
                ty: *t,
                mutable: *m,
                mail: None,
                state: false,
            });
        }
    }
    if owner == Owner::TopLevel && declaration_id.is_some_and(|id| g.exclusive_mutators.contains(&id)) {
        cx.fresh_copy_roots.insert(0);
    }
    cx.scopes.push(Vec::new());
    let tbody = cx.stmts(body)?;
    if ret != Type::Void && !returns(&tbody) {
        let what = if matches!(owner, Owner::TopLevel) { "fnc" } else { "method" };
        return Err(Diagnostic::new(
            pos,
            "E_RETURN",
            format!("non-void {what} '{label}' must explicitly return on every path"),
        ));
    }
    Ok((tbody, cx.locals))
}

/// Definite-return analysis matching the Java reference: an `if` returns
/// only with an `else` whose every arm returns; an unconditional `loop`
/// without a `break` never falls through; `while true` is not special.
fn returns(body: &[TStmt]) -> bool {
    body.iter().any(|s| match s {
        TStmt::Return(_) | TStmt::Throw(_) | TStmt::Unreachable => true,
        TStmt::If(arms, Some(other)) => arms.iter().all(|(_, b)| returns(b)) && returns(other),
        TStmt::Loop { cond: None, body, .. } => !breaks(body),
        TStmt::Block(b) => returns(b),
        _ => false,
    })
}

/// Checks a typed `on_start`: it only computes and sets fields, and on every way
/// out each field declared without a value has one.
struct StartCheck<'a> {
    actor: &'a ActorInfo,
    pos: Pos,
}

impl StartCheck<'_> {
    fn run(&self, body: &[TStmt]) -> R<()> {
        let mut set = BTreeSet::new();
        if self.stmts(body, &mut set)? {
            self.finished(&set)?;
        }
        Ok(())
    }

    fn field(&self, slot: u32) -> &FieldInfo {
        self.actor.fields.iter().find(|f| f.slot == slot).expect("a state slot of this actor")
    }

    fn finished(&self, set: &BTreeSet<u32>) -> R<()> {
        match self.actor.fields.iter().find(|f| f.mode == FieldMode::ActorStart && !set.contains(&f.slot)) {
            Some(f) => Err(Diagnostic::new(self.pos, "E_UNINITIALIZED",
                format!("on_start of actor '{}' must set the field '{}' on every path", self.actor.name, f.name))),
            None => Ok(()),
        }
    }

    /// Whether control can reach the end. `set` then holds the fields that
    /// certainly have a value there.
    fn stmts(&self, body: &[TStmt], set: &mut BTreeSet<u32>) -> R<bool> {
        for s in body {
            let goes_on = match s {
                TStmt::GlobalSet(slot, value) => {
                    self.expr(value, set)?;
                    let f = self.field(*slot);
                    if f.mode != FieldMode::ActorStart {
                        return Err(Diagnostic::new(self.pos, "E_UNSUPPORTED",
                            format!("on_start sets '{0}', which already has a first value; declare it without one: let {1} {0};",
                                f.name, if f.ty == Type::Bool { "bool" } else { "int" })));
                    }
                    set.insert(*slot);
                    true
                }
                TStmt::Expr(TE { e: TExpr::InlineTask { body, value }, .. }) => {
                    let goes_on = self.stmts(body, set)?;
                    if let Some(v) = value {
                        self.expr(v, set)?;
                    }
                    goes_on
                }
                TStmt::Set(_, e) | TStmt::Expr(e) => {
                    self.expr(e, set)?;
                    true
                }
                TStmt::Block(b) => self.stmts(b, set)?,
                TStmt::If(arms, other) => {
                    let mut ends: Vec<BTreeSet<u32>> = Vec::new();
                    for (cond, b) in arms {
                        self.expr(cond, set)?;
                        let mut end = set.clone();
                        if self.stmts(b, &mut end)? {
                            ends.push(end);
                        }
                    }
                    let mut end = set.clone();
                    if self.stmts(other.as_deref().unwrap_or(&[]), &mut end)? {
                        ends.push(end);
                    }
                    let goes_on = !ends.is_empty();
                    if let Some(first) = ends.pop() {
                        *set = ends.iter().fold(first, |all, e| &all & e);
                    }
                    goes_on
                }
                // What a loop sets does not count: it may not run at all.
                TStmt::Loop { cond, body, update } => {
                    if let Some(c) = cond {
                        self.expr(c, set)?;
                    }
                    let mut inside = set.clone();
                    self.stmts(body, &mut inside)?;
                    self.stmts(update, &mut set.clone())?;
                    true
                }
                TStmt::Return(None) => {
                    self.finished(set)?;
                    false
                }
                TStmt::Break | TStmt::Continue | TStmt::Unreachable => false,
                TStmt::DebugSite { .. } => true,
                _ => return Err(self.only_state()),
            };
            if !goes_on {
                return Ok(false);
            }
        }
        Ok(true)
    }

    fn only_state(&self) -> Diagnostic {
        Diagnostic::new(self.pos, "E_UNSUPPORTED",
            format!("on_start of actor '{}' may only compute values and set fields yet: no calls, output, send or spawn", self.actor.name))
    }

    fn expr(&self, e: &TE, set: &BTreeSet<u32>) -> R<()> {
        let effect = any_in(e, &|n| !matches!(n.e,
            TExpr::I64(_) | TExpr::Bool(_) | TExpr::Local(_) | TExpr::GlobalGet(_) | TExpr::Neg(_) | TExpr::Not(_)
            | TExpr::Bin(..) | TExpr::Xor(..) | TExpr::Ternary(..) | TExpr::InlineTask { .. }));
        let writes = any_in(e, &|n| matches!(&n.e, TExpr::InlineTask { body, .. }
            if body.iter().any(|s| !matches!(s, TStmt::DebugSite { .. }))));
        if effect || writes {
            return Err(self.only_state());
        }
        let early = std::cell::Cell::new(None);
        any_in(e, &|n| match n.e {
            TExpr::GlobalGet(slot) if self.field(slot).mode == FieldMode::ActorStart && !set.contains(&slot) => {
                early.set(Some(slot));
                true
            }
            _ => false,
        });
        match early.get() {
            Some(slot) => Err(Diagnostic::new(self.pos, "E_UNINITIALIZED",
                format!("on_start of actor '{}' reads the field '{}' before it has a value", self.actor.name, self.field(slot).name))),
            None => Ok(()),
        }
    }
}

/// Whether any expression node in `body` satisfies `f`.
fn any_in_stmts(body: &[TStmt], f: &dyn Fn(&TE) -> bool) -> bool {
    body.iter().any(|s| match s {
        TStmt::InitializeField(_, e, _) | TStmt::Set(_, e) | TStmt::GlobalSet(_, e) | TStmt::Expr(e) | TStmt::Throw(e) | TStmt::Return(Some(e)) => any_in(e, f),
        TStmt::FieldSet { obj, value, .. } => any_in(obj, f) || any_in(value, f),
        TStmt::If(arms, other) => {
            arms.iter().any(|(c, b)| any_in(c, f) || any_in_stmts(b, f)) || other.as_ref().is_some_and(|b| any_in_stmts(b, f))
        }
        TStmt::Loop { cond, body, update } => {
            cond.as_ref().is_some_and(|c| any_in(c, f)) || any_in_stmts(body, f) || any_in_stmts(update, f)
        }
        TStmt::ForIn { source, body, .. } => any_in(source, f) || any_in_stmts(body, f),
        TStmt::Block(b) => any_in_stmts(b, f),
        TStmt::Return(None) | TStmt::Break | TStmt::Continue | TStmt::Unreachable | TStmt::DebugSite { .. } => false,
    })
}

fn any_in(e: &TE, f: &dyn Fn(&TE) -> bool) -> bool {
    if f(e) {
        return true;
    }
    match &e.e {
        TExpr::Trap { value, .. } => any_in(value, f),
        TExpr::Neg(a) | TExpr::Not(a) | TExpr::FNeg(a) | TExpr::IntToFloat(a) => any_in(a, f),
        TExpr::Bin(_, a, b) | TExpr::Xor(a, b) => any_in(a, f) || any_in(b, f),
        TExpr::Ternary(c, a, b) => any_in(c, f) || any_in(a, f) || any_in(b, f),
        TExpr::InlineTask { body, value } => any_in_stmts(body, f)
            || value.as_ref().is_some_and(|v| any_in(v, f)),
        TExpr::Str(_, a, b) => any_in(a, f) || b.as_ref().is_some_and(|b| any_in(b, f)),
        TExpr::Call(_, args) => args.iter().any(|a| any_in(a, f)),
        TExpr::AdtNew { payload, .. } => payload.as_ref().is_some_and(|p| any_in(p, f)),
        TExpr::AdtIs { obj, .. } | TExpr::AdtPayload(obj) => any_in(obj, f),
        TExpr::AdtPropagate { source, .. } => any_in(source, f),
        TExpr::Print { value, .. } | TExpr::PrintStrVal { value, .. } => any_in(value, f),
        TExpr::FieldGet { obj, .. } | TExpr::PrintObj { obj, .. } => any_in(obj, f),
        TExpr::Send { target, value, .. } => any_in(target, f) || any_in(value, f),
        TExpr::Spawn(_, values) => values.iter().any(|(_, v)| any_in(v, f)),
        _ => false,
    }
}

/// An actual ordinary throw, including one nested in a conditional or loop.
fn guest_eh_in_stmts(body: &[TStmt]) -> bool {
    body.iter().any(|s| match s {
        TStmt::Throw(_) => true,
        TStmt::If(arms, other) => arms.iter().any(|(_, b)| guest_eh_in_stmts(b))
            || other.as_ref().is_some_and(|b| guest_eh_in_stmts(b)),
        TStmt::Loop { body, update, .. } =>
            guest_eh_in_stmts(body) || guest_eh_in_stmts(update),
        TStmt::ForIn { body, .. } => guest_eh_in_stmts(body),
        TStmt::Block(b) => guest_eh_in_stmts(b),
        _ => false,
    })
}

fn uses_str(e: &TE) -> bool {
    e.ty == Type::Str
        || matches!(e.e, TExpr::Str(..) | TExpr::StrConst(..) | TExpr::PrintStrVal { .. })
        || matches!(&e.e, TExpr::PrintObj { pieces, .. } if pieces.iter().any(|p| matches!(p, PrintPiece::Field(_, Type::Str))))
}

fn uses_concat(e: &TE) -> bool {
    matches!(e.e, TExpr::Str(StrOp::Concat, ..))
}

/// Whether a loop body contains a `break` that targets this loop.
fn breaks(body: &[TStmt]) -> bool {
    body.iter().any(|s| match s {
        TStmt::Break => true,
        TStmt::If(arms, other) => arms.iter().any(|(_, b)| breaks(b)) || other.as_ref().is_some_and(|b| breaks(b)),
        TStmt::Block(b) => breaks(b),
        _ => false,
    })
}

impl<'a> FnCx<'a> {
    fn new(g: &'a Globals<'a>, owner: Owner, ret: Type, imports: &'a mut Vec<Import>, data: &'a mut Vec<u8>) -> Self {
        FnCx {
            g,
            owner,
            ret,
            scopes: vec![Vec::new()],
            locals: Vec::new(),
            nparams: 0,
            loops: 0,
            loop_floors: Vec::new(),
            return_divisor: None,
            dead_division_arm: false,
            moved: BTreeSet::new(),
            fresh_copy_roots: BTreeSet::new(),
            nested_linear: true,
            guard: None,
            mutable_method_receiver: false,
            nested_groups: BTreeMap::new(),
            next_nested_group: 0,
            imports,
            data,
        }
    }

    fn tn(&self, t: Type) -> String {
        self.g.tn(t)
    }

    fn actor_name(&self) -> Option<&str> {
        match self.owner {
            Owner::Actor { a } => Some(&self.g.actors[a as usize].name),
            _ => None,
        }
    }

    fn lookup(&self, name: &str) -> Option<&Local> {
        self.scopes.iter().rev().flat_map(|s| s.iter().rev()).find(|l| l.name == name)
    }

    fn resolve(&self, t: Type, pos: Pos) -> R<Type> {
        let classes: Vec<String> = self.g.classes.iter().map(|c| c.name.clone()).collect();
        let actors: Vec<String> = self.g.actors.iter().map(|a| a.name.clone()).collect();
        let t = resolve(t, self.g.type_names, &classes, self.g.enums, &actors)?;
        if let Some(a) = self.actor_name() {
            actor_type_ok(self.g, a, t, pos)?;
        }
        Ok(t)
    }

    fn declare(&mut self, name: &str, ty: Type, mutable: bool, pos: Pos) -> R<u32> {
        self.declare_local(name, ty, mutable, false, pos)
    }

    // Stage the lexical-shadowing change in the copied scalar subset only.
    // Parameters, fixed locals and non-scalar lifetimes remain fail-closed.
    fn declare_local(&mut self, name: &str, ty: Type, mutable: bool,
                     scalar_let_shadow: bool, pos: Pos) -> R<u32> {
        if let Some(previous) = self.scopes.last().unwrap().iter().rev().find(|l| l.name == name) {
            let eligible = scalar_let_shadow && mutable && previous.mutable
                && previous.mail.is_none() && !previous.state && previous.slot >= self.nparams
                && matches!(previous.ty, Type::Int | Type::Bool)
                && matches!(ty, Type::Int | Type::Bool);
            if !eligible {
                return Err(Diagnostic::new(pos, "E_DUPLICATE", format!("duplicate binding '{name}'")));
            }
        }
        if name == "self" {
            return Err(Diagnostic::new(pos, "E_RESERVED", "'self' cannot be rebound"));
        }
        let slot = self.temp(ty, pos)?;
        self.scopes.last_mut().unwrap().push(Local {
            name: name.to_string(),
            slot,
            ty,
            mutable,
            mail: None,
            state: false,
        });
        Ok(slot)
    }

    /// A fresh unnamed local.
    fn temp(&mut self, ty: Type, pos: Pos) -> R<u32> {
        if self.locals.len() >= MAX_LOCALS {
            return Err(Diagnostic::new(
                pos,
                "E_SOURCE_LIMIT",
                format!("more than {MAX_LOCALS} locals in one function"),
            ));
        }
        let slot = self.nparams + self.locals.len() as u32;
        self.locals.push(ty);
        Ok(slot)
    }

    fn has_mutable_nested(&self, ty: Type) -> bool {
        matches!(ty, Type::Class(ci) if self.g.classes[ci as usize].fields.iter().any(|f|
            matches!(f.ty, Type::Class(child) if f.referent_mutable || (f.fixed_val && !self.g.classes[child as usize].immutable_leaf))))
    }
    fn nested_unique(&self, root: u32, offset: u32) -> bool {
        self.nested_groups.get(&(root, offset)).is_some_and(|group|
            self.nested_groups.values().filter(|g| *g == group).take(2).count() == 1)
    }
    fn new_nested_group(&mut self, root: u32, offset: u32, pos: Pos) -> R<()> {
        self.next_nested_group = self.next_nested_group.checked_add(1).ok_or_else(||
            Diagnostic::new(pos, "E_COPY_GRAPH_BUDGET", "nested identity counter exhausted"))?;
        self.nested_groups.insert((root, offset), self.next_nested_group);
        Ok(())
    }

    // No actor reference, object owner or non-scalar temporary may enter the
    // first pure-inline profile, including through a parent lexical capture.
    // The existing checker proves types and loans before this admission gate.
    // Independently inspect typed operands: a scalar result alone does not
    // prove that evaluation is free of ownership, allocation or host effects.
    fn pure_inline_scalar_value(value: &TE) -> bool {
        if !matches!(value.ty, Type::Int | Type::Bool | Type::Void) {
            return false;
        }
        match &value.e {
            TExpr::I64(_) | TExpr::Bool(_) | TExpr::Local(_) => true,
            TExpr::Neg(v) | TExpr::Not(v) => Self::pure_inline_scalar_value(v),
            TExpr::Bin(_, a, b) =>
                Self::pure_inline_scalar_value(a) && Self::pure_inline_scalar_value(b),
            TExpr::Ternary(c, a, b) => c.ty == Type::Bool
                && Self::pure_inline_scalar_value(c)
                && Self::pure_inline_scalar_value(a)
                && Self::pure_inline_scalar_value(b),
            TExpr::InlineTask { body, value } => Self::pure_inline_scalar_body(body)
                && value.as_ref().is_none_or(|v| Self::pure_inline_scalar_value(v)),
            _ => false,
        }
    }

    fn pure_inline_scalar_body(body: &[TStmt]) -> bool {
        body.iter().all(|s| match s {
            TStmt::InitializeField(_, value, _) | TStmt::Set(_, value) | TStmt::Expr(value) =>
                Self::pure_inline_scalar_value(value),
            TStmt::Block(nested) => Self::pure_inline_scalar_body(nested),
            TStmt::If(arms, otherwise) => arms.iter().all(|(cond, branch)|
                cond.ty == Type::Bool && Self::pure_inline_scalar_value(cond)
                    && Self::pure_inline_scalar_body(branch))
                && otherwise.as_ref().is_none_or(|x| Self::pure_inline_scalar_body(x)),
            TStmt::DebugSite { .. } => true,
            _ => false,
        })
    }

    fn scoped(&mut self, body: &[Stmt]) -> R<Vec<TStmt>> {
        self.scopes.push(Vec::new());
        let r = self.stmts(body);
        if let Some(ended) = self.scopes.pop() {
            for l in ended {
                self.nested_groups.retain(|(root, _), _| *root != l.slot);
                self.fresh_copy_roots.remove(&l.slot);
            }
        }
        r
    }

    fn looped(&mut self, body: &[Stmt]) -> R<Vec<TStmt>> {
        self.loops += 1;
        self.loop_floors.push(self.nparams + self.locals.len() as u32);
        let r = self.scoped(body);
        self.loop_floors.pop();
        self.loops -= 1;
        r
    }

    // This is deliberately not general flow-sensitive range analysis. Only a
    // typed single-arm terminal guard on an immutable parameter can provide
    // a fact, and only to the immediately following direct return statement.
    fn positive_parameter_after(&self, prior: Option<&TStmt>, next: &Stmt) -> Option<u32> {
        if self.owner != Owner::TopLevel || self.scopes.len() != 2 || self.loops != 0
            || self.ret != Type::Int || !matches!(next, Stmt::Return(Some(_), _))
        {
            return None;
        }
        let TStmt::If(arms, None) = prior? else { return None; };
        let [(condition, body)] = arms.as_slice() else { return None; };
        if !matches!(body.as_slice(), [TStmt::Return(Some(_))] | [TStmt::DebugSite { .. }, TStmt::Return(Some(_))]) {
            return None;
        }
        let TExpr::Bin(BinOp::Le, left, right) = &condition.e else { return None; };
        let TExpr::Local(slot) = &left.e else { return None; };
        if left.ty != Type::Int || right.ty != Type::Int
            || !matches!(&right.e, TExpr::I64(0)) || *slot >= self.nparams
        {
            return None;
        }
        self.scopes.first()?.iter().any(|local| {
            local.slot == *slot && local.ty == Type::Int && !local.mutable && local.mail.is_none()
        }).then_some(*slot)
    }

    fn stmts(&mut self, body: &[Stmt]) -> R<Vec<TStmt>> {
        let mut checked = Vec::with_capacity(body.len());
        let mut last_site = None;
        for stmt in body {
            let fact = self.positive_parameter_after(checked.last(), stmt);
            let previous = std::mem::replace(&mut self.return_divisor, fact);
            // One source statement may have been parsed into several; it is one site.
            let site = self.debug_site(stmt).filter(|s| match s {
                TStmt::DebugSite { pos, .. } => last_site.replace(*pos) != Some(*pos),
                _ => true,
            });
            let result = self.stmt(stmt);
            self.return_divisor = previous;
            checked.extend(site);
            checked.push(result?);
        }
        Ok(checked)
    }

    /// Scalars a debugger may read before `stmt` runs, innermost binding first.
    fn debug_site(&self, stmt: &Stmt) -> Option<TStmt> {
        if !self.g.debug_sites { return None; }
        let pos = match stmt {
            Stmt::Bind { pos, .. } | Stmt::Assign { pos, .. } | Stmt::FieldAssign { pos, .. }
            | Stmt::If { pos, .. } | Stmt::While { pos, .. } | Stmt::Loop { pos, .. }
            | Stmt::For { pos, .. } | Stmt::ForIn { pos, .. } | Stmt::Match { pos, .. } => *pos,
            Stmt::Throw(_, pos) | Stmt::Yield(_, pos) | Stmt::YieldFrom(_, pos)
            | Stmt::Return(_, pos) | Stmt::Break(pos) | Stmt::Continue(pos) => *pos,
            Stmt::Expr(e) => e.pos,
            _ => return None,
        };
        let mut visible: Vec<(String, u32, Type)> = Vec::new();
        let mut seen: BTreeSet<&str> = BTreeSet::new();
        for l in self.scopes.iter().rev().flat_map(|s| s.iter().rev()) {
            // A name hides the outer one of the same name, also when its own value cannot be shown.
            if !seen.insert(&l.name) { continue; }
            // Compiler-made names contain '$' or start with NUL.
            let made = l.name.contains('$') || l.name.starts_with('\0');
            if !made && !l.state && l.mail != START_VALUES && matches!(l.ty, Type::Int | Type::Bool) {
                visible.push((l.name.clone(), l.slot, l.mail.unwrap_or(l.ty)));
            }
        }
        visible.reverse();
        Some(TStmt::DebugSite { pos, visible })
    }

    fn cond(&mut self, e: &Expr, what: &str) -> R<TE> {
        let c = self.expr(e)?;
        if c.ty != Type::Bool {
            return Err(type_err(
                e.pos,
                format!("{what} condition must have type bool, found {}", self.tn(c.ty)),
            ));
        }
        Ok(c)
    }

    fn stmt(&mut self, s: &Stmt) -> R<TStmt> {
        if !matches!(s, Stmt::Bind { .. } | Stmt::Assign { .. } | Stmt::FieldAssign { .. } | Stmt::Expr(_) | Stmt::Return(..) | Stmt::Block(_)) {
            self.nested_linear = false;
            self.nested_groups.clear();
        }
        if self.guard.is_some() {
            if let Stmt::Return(_, pos) | Stmt::Throw(_, pos) = s {
                return Err(Diagnostic::new(*pos, "E_UNSUPPORTED_CRITICAL",
                    "handle_state can be left only at its end; return a value as the last statement"));
            }
        }
        Ok(match s {
            Stmt::Bind { kind, name, ty, init, pos } => {
                let want = match ty {
                    Some(t) => Some(self.resolve(*t, *pos)?),
                    None => None,
                };
                let shared_source = match &init.kind {
                    ExprKind::Call(op, args) if op == "$copy_shallow" => args.first().and_then(|e|
                        if let ExprKind::Var(n) = &e.kind { self.lookup(n).map(|l| l.slot) } else { None }),
                    _ => None,
                };
                let v = match &init.kind {
                    ExprKind::Call(op, args) if matches!(op.as_str(), "$copy_shallow" | "$copy_deep") =>
                        self.copy_value(op, args, init.pos, true)?,
                    _ => match want {
                        Some(t) => self.consume_expected(init, t)?,
                        None => self.consume(init)?,
                    },
                };
                if let Some(t) = want {
                    if t != v.ty {
                        return Err(type_err(
                            init.pos,
                            format!(
                                "binding '{name}' has type {} but its initializer has type {}",
                                self.tn(t),
                                self.tn(v.ty)
                            ),
                        ));
                    }
                }
                // Unowned generator-valued locals could escape a close path.
                if v.ty == Type::GeneratorInt {
                    return Err(Diagnostic::new(*pos, "E_GENERATOR_OWNERSHIP",
                        "generator handles must be consumed by for-in until owned bindings support close"));
                }
                let is_let = *kind == BindKind::Let;
                let slot = self.declare_local(name, v.ty, is_let, is_let, *pos)?;
                if self.owner == Owner::TopLevel && matches!(v.ty, Type::Class(_))
                    && (matches!(init.kind, ExprKind::New(..)) || matches!(&init.kind,
                        ExprKind::Call(op, _) if matches!(op.as_str(), "$copy_shallow" | "$copy_deep"))) {
                    self.fresh_copy_roots.insert(slot);
                    if self.nested_linear {
                        if let Type::Class(ci) = v.ty {
                            let offsets: Vec<u32> = self.g.classes[ci as usize].fields.iter()
                                .filter(|f| matches!(f.ty, Type::Class(child) if f.referent_mutable || (f.fixed_val && !self.g.classes[child as usize].immutable_leaf)))
                                .map(|f| f.slot).collect();
                            for offset in offsets {
                                if let Some(source) = shared_source {
                                    let group = *self.nested_groups.get(&(source, offset)).ok_or_else(||
                                        Diagnostic::new(*pos, "E_COPY_UNPROVEN", "missing source field identity"))?;
                                    self.nested_groups.insert((slot, offset), group);
                                } else {
                                    self.new_nested_group(slot, offset, *pos)?;
                                }
                            }
                        }
                    }
                }
                // Dollar-prefixed internal identifiers cannot be spelled by guest code.
                if name.starts_with("$struct_field_") || name.starts_with("$struct_copy_") || name.starts_with("$struct_shape_") {
                    let field = name.rsplit_once('_').and_then(|(_, n)| n.parse().ok())
                        .ok_or_else(|| Diagnostic::new(*pos, "E_STRUCT_SLOT", "invalid internal field slot"))?;
                    TStmt::InitializeField(slot, v, field)
                } else { TStmt::Set(slot, v) }
            }
            Stmt::Assign { name, value, arrow, pos } => {
                let (slot, ty, mutable, mail) = match self.lookup(name) {
                    Some(l) => (l.slot, l.ty, l.mutable, l.mail.is_some()),
                    None => return Err(Diagnostic::new(*pos, "E_UNBOUND", format!("unknown name '{name}'"))),
                };
                if !mutable || mail {
                    return Err(Diagnostic::new(
                        *pos,
                        "E_IMMUTABLE",
                        format!("cannot reassign val binding '{name}'"),
                    ));
                }
                if self.has_mutable_nested(ty) {
                    return Err(Diagnostic::new(*pos, "E_COPY_UNPROVEN", "mutable nested root rebinding is unproved"));
                }
                if *arrow && transfers_place(value, ty) {
                    return Err(Diagnostic::new(value.pos, "E_OWNERSHIP",
                        format!("transferring a named {} with '<-' is not supported by the browser compiler yet; use a fresh value", self.tn(ty))));
                }
                let v = self.consume_expected(value, ty)?;
                if v.ty != ty {
                    return Err(type_err(
                        value.pos,
                        format!("cannot assign {} to '{name}' of type {}", self.tn(v.ty), self.tn(ty)),
                    ));
                }
                // Rebinding cannot recover this narrow fresh-root proof.
                self.fresh_copy_roots.remove(&slot);
                // a reassigned object binding owns a value again
                self.moved.remove(&slot);
                // Dollar-prefixed internal identifiers cannot be spelled by guest code.
                if name.starts_with("$struct_scratch_") {
                    let field = name.rsplit_once('_').and_then(|(_, n)| n.parse().ok())
                        .ok_or_else(|| Diagnostic::new(*pos, "E_STRUCT_SLOT", "invalid internal field slot"))?;
                    TStmt::InitializeField(slot, v, field)
                } else { TStmt::Set(slot, v) }
            }
            Stmt::FieldAssign { target, field, value, pos } => self.field_assign(target, field, value, *pos)?,
            Stmt::Expr(e) => {
                let v = self.expr(e)?;
                if v.ty == Type::GeneratorInt {
                    return Err(Diagnostic::new(e.pos, "E_GENERATOR_OWNERSHIP",
                        "discarding an unclosed generator handle is prohibited"));
                }
                match v.e {
                    // Nobody reads the answer, so the program needs no host
                    // that can give one.
                    TExpr::Send { target, value, answer: true } => {
                        let asked = self.imports.iter_mut().rev().find(|i| **i == Import::ActorSendResult);
                        *asked.expect("a send registers its import") = Import::ActorSend;
                        TStmt::Expr(TE { e: TExpr::Send { target, value, answer: false }, ty: Type::Void })
                    }
                    // A guard used as a statement is just its statements.
                    TExpr::InlineTask { body, value: None } if matches!(e.kind, ExprKind::HandleState { .. }) =>
                        TStmt::Block(body),
                    _ => TStmt::Expr(v),
                }
            }
            Stmt::Throw(error, pos) => self.guest_throw(error, *pos)?,
            Stmt::Yield(_, pos) | Stmt::YieldFrom(_, pos) => {
                return Err(Diagnostic::new(*pos, "E_YIELD",
                    "yield and yield* require a compiled generator continuation"));
            }
            Stmt::ForIn { name, source, body, pos } => {
                let gen = self.consume(source)?;
                if gen.ty != Type::GeneratorInt {
                    return Err(type_err(source.pos,
                        format!("for-in expects Generator<int>, found {}", self.tn(gen.ty))));
                }
                if !generator_forin_safe_body(body) {
                    return Err(Diagnostic::new(*pos, "E_UNSUPPORTED",
                        "generator for-in body has effects requiring exception/cancellation-safe unwinding"));
                }
                // This first slice owns a fresh handle produced by a direct
                // generator call. No aliasing or escaping local handles.
                if !matches!(gen.e, TExpr::Call(_, _)) {
                    return Err(Diagnostic::new(source.pos, "E_GENERATOR_OWNERSHIP",
                        "for-in currently requires a fresh generator call"));
                }
                let handle_slot = self.temp(Type::GeneratorInt, *pos)?;
                self.scopes.push(Vec::new());
                let checked = (|| {
                    let value_slot = self.declare(name, Type::Int, false, *pos)?;
                    let body = self.looped(body)?;
                    Ok(TStmt::ForIn { source: gen, handle_slot, value_slot, body })
                })();
                self.scopes.pop();
                checked?
            }
            Stmt::Return(v, pos) => match (v, self.ret) {
                (None, Type::Void) => TStmt::Return(None),
                (None, t) => {
                    return Err(Diagnostic::new(
                        *pos,
                        "E_RETURN",
                        format!("return needs a value of type {}", self.tn(t)),
                    ))
                }
                (Some(e), Type::Void) => return Err(type_err(e.pos, "a void fnc cannot return a value")),
                (Some(e), t) => {
                    let v = self.consume_expected(e, t)?;
                    if v.ty != t {
                        return Err(type_err(
                            e.pos,
                            format!("return value has type {} but expected {}", self.tn(v.ty), self.tn(t)),
                        ).type_mismatch(self.tn(t), self.tn(v.ty)));
                    }
                    TStmt::Return(Some(v))
                }
            },
            Stmt::If { arms, otherwise, .. } => {
                // Ownership after the if is the union over arms that can
                // fall through; arms that always return do not contribute.
                let mut out = Vec::new();
                let mut after: BTreeSet<u32> = BTreeSet::new();
                for (c, b) in arms {
                    let c = self.cond(c, "if")?;
                    let at_cond = self.moved.clone();
                    let body = self.scoped(b)?;
                    if !returns(&body) {
                        after.extend(self.moved.iter().copied());
                    }
                    self.moved = at_cond;
                    out.push((c, body));
                }
                let other = match otherwise {
                    Some(b) => {
                        let body = self.scoped(b)?;
                        if !returns(&body) {
                            after.extend(self.moved.iter().copied());
                        }
                        Some(body)
                    }
                    None => {
                        after.extend(self.moved.iter().copied());
                        None
                    }
                };
                self.moved = after;
                TStmt::If(out, other)
            }
            Stmt::While { cond, body, .. } => {
                let c = self.cond(cond, "while")?;
                let body = self.looped(body)?;
                TStmt::Loop {
                    cond: Some(c),
                    body,
                    update: Vec::new(),
                }
            }
            Stmt::Loop { body, .. } => {
                let body = self.looped(body)?;
                TStmt::Loop {
                    cond: None,
                    body,
                    update: Vec::new(),
                }
            }
            Stmt::For {
                init, cond, update, body, ..
            } => {
                self.scopes.push(Vec::new());
                let r = (|| {
                    let mut out = Vec::new();
                    if let Some(i) = init {
                        out.push(self.stmt(i)?);
                    }
                    let c = match cond {
                        Some(c) => Some(self.cond(c, "for")?),
                        None => None,
                    };
                    let b = self.looped(body)?;
                    let u = match update {
                        Some(u) => vec![self.stmt(u)?],
                        None => Vec::new(),
                    };
                    out.push(TStmt::Loop {
                        cond: c,
                        body: b,
                        update: u,
                    });
                    Ok(TStmt::Block(out))
                })();
                self.scopes.pop();
                r?
            }
            Stmt::Break(pos) | Stmt::Continue(pos) => {
                if self.loops == 0 {
                    let w = if matches!(s, Stmt::Break(_)) { "break" } else { "continue" };
                    return Err(Diagnostic::new(
                        *pos,
                        "E_LOOP",
                        format!("'{w}' may only appear inside loop, while or for"),
                    ));
                }
                if matches!(s, Stmt::Break(_)) {
                    TStmt::Break
                } else {
                    TStmt::Continue
                }
            }
            Stmt::Block(b) => TStmt::Block(self.scoped(b)?),
            Stmt::Match { subject, arms, pos } => self.match_stmt(subject, arms, *pos)?,
        })
    }

    /// `match`: the subject is evaluated once into a temp; arms are tried in
    /// source order; a guard runs only after its pattern matched. The checker
    /// rejects unreachable arms and requires exhaustiveness (Java reference:
    /// "unreachable match arm", "non-exhaustive match").
    fn match_stmt(&mut self, subject: &Expr, arms: &[MatchArm], pos: Pos) -> R<TStmt> {
        let subj = self.value(subject)?;
        let sty = subj.ty;
        // Expand only the parser-owned approval arm before ordinary match
        // checking. The subject is already checked once, and the existing
        // match lowering evaluates it once into a temp. Ordinary Return
        // checking handles type compatibility, ownership and cleanup.
        let lowered;
        let arms = if let Some(MatchArm {
            pattern: Pattern::Approval { binding, selectors }, ..
        }) = arms.first() {
            let mut a = arms.to_vec();
            let (pattern, guard) = Self::conditional_approval(sty, binding, selectors.as_ref(), pos)?;
            a[0].pattern = pattern;
            a[0].guard = guard;
            lowered = a;
            lowered.as_slice()
        } else { arms };
        if matches!(sty, Type::OptionInt | Type::ResultIntStr | Type::OptionResultIntStr | Type::SendResult) {
            return self.match_adt(subj, arms, pos);
        }
        if !matches!(sty, Type::Int | Type::Bool | Type::Enum(_) | Type::Float | Type::Str) {
            return Err(Diagnostic::new(
                subject.pos,
                "E_UNSUPPORTED",
                format!("matching a {} value is not supported by the browser compiler yet", self.tn(sty)),
            ));
        }
        let tmp = self.temp(sty, pos)?;
        let get = || TE {
            e: TExpr::Local(tmp),
            ty: sty,
        };
        let variants = match sty {
            Type::Enum(e) => self.g.enums[e as usize].variants.len(),
            Type::Bool => 2,
            _ => usize::MAX,
        };
        let mut seen: BTreeSet<i64> = BTreeSet::new();
        let mut covered = false;
        let mut out = Vec::new();
        let mut match_setup = vec![TStmt::Set(tmp, subj)];
        let mut after: BTreeSet<u32> = BTreeSet::new();
        for (i, arm) in arms.iter().enumerate() {
            if covered {
                return Err(Diagnostic::new(
                    arm.pos,
                    "E_MATCH",
                    format!("unreachable match arm {}: earlier arms already match every value", i + 1),
                ));
            }
            let (pattern, alias) = match &arm.pattern {
                Pattern::Alias { inner, name, ty, rebind } => {
                    if !matches!(sty, Type::Int | Type::Bool) {
                        return Err(Diagnostic::new(arm.pos, "E_UNSUPPORTED", "match aliases require a copied scalar subject"));
                    }
                    if let Some(t) = *ty {
                        let t = self.resolve(t, arm.pos)?;
                        if t != sty { return Err(type_err(arm.pos, "match alias annotation must equal the subject type")); }
                    }
                    (inner.as_ref(), Some((name.as_str(), *rebind)))
                }
                p => (p, None),
            };
            // (pattern test, literal key for reachability, binding name)
            let (test, keys, bind): (Option<TE>, Option<Vec<i64>>, Option<&str>) = match pattern {
                Pattern::Alias { .. } => return Err(Diagnostic::new(arm.pos, "E_SYNTAX", "nested alias")),
                Pattern::Approval { .. } => return Err(Diagnostic::new(arm.pos, "E_MATCH", "conditional approval outside checked gate")),
                Pattern::Wild => (None, None, None),
                Pattern::Bind(n) => (None, None, Some(n.as_str())),
                Pattern::Int(v) => {
                    if sty != Type::Int {
                        return Err(type_err(arm.pos, format!("int pattern cannot match a {} value", self.tn(sty))));
                    }
                    let lit = TE {
                        e: TExpr::I64(*v),
                        ty: Type::Int,
                    };
                    (
                        Some(TE {
                            e: TExpr::Bin(BinOp::Eq, Box::new(get()), Box::new(lit)),
                            ty: Type::Bool,
                        }),
                        Some(vec![*v]),
                        None,
                    )
                }
                Pattern::ConstSet { ints, bools, types } => {
                    if types.contains(&sty) {
                        (None, None, None)
                    } else {
                        let literals: Vec<TE> = match sty {
                            Type::Int => ints.iter().map(|v| TE { e: TExpr::I64(*v), ty: sty }).collect(),
                            Type::Bool => bools.iter().map(|v| TE { e: TExpr::Bool(*v), ty: sty }).collect(),
                            _ => Vec::new(),
                        };
                        if literals.is_empty() {
                            return Err(Diagnostic::new(arm.pos, "E_MATCH", "stored pattern set has no alternative for subject"));
                        }
                        let keys = if sty == Type::Int { ints.clone() } else { bools.iter().map(|b| i64::from(*b)).collect() };
                        let mut test = TE { e: TExpr::Bool(false), ty: Type::Bool };
                        for lit in literals.into_iter().rev() {
                            let eq = TE { e: TExpr::Bin(BinOp::Eq, Box::new(get()), Box::new(lit)), ty: Type::Bool };
                            test = TE { e: TExpr::Ternary(Box::new(eq),
                                Box::new(TE { e: TExpr::Bool(true), ty: Type::Bool }), Box::new(test)), ty: Type::Bool };
                        }
                        (Some(test), Some(keys), None)
                    }
                }
                Pattern::StaticTypes(types) => {
                    if !types.contains(&sty) {
                        return Err(Diagnostic::new(arm.pos, "E_MATCH",
                            "unreachable type arm: subject has no listed static scalar type"));
                    }
                    (None, None, None)
                }
                Pattern::InInts(values) => {
                    if sty != Type::Int {
                        return Err(type_err(arm.pos, "int membership requires an int subject"));
                    }
                    if values.is_empty() || values.len() > 64 {
                        return Err(Diagnostic::new(arm.pos, "E_MATCH", "invalid membership list size"));
                    }
                    // Reuse the once-evaluated scrutinee and existing lazy
                    // conditional IR; emit one body, no temporary guest array.
                    let mut test = TE { e: TExpr::Bool(false), ty: Type::Bool };
                    for v in values.iter().rev() {
                        let eq = TE {
                            e: TExpr::Bin(BinOp::Eq, Box::new(get()),
                                Box::new(TE { e: TExpr::I64(*v), ty: Type::Int })),
                            ty: Type::Bool,
                        };
                        test = TE {
                            e: TExpr::Ternary(Box::new(eq),
                                Box::new(TE { e: TExpr::Bool(true), ty: Type::Bool }),
                                Box::new(test)),
                            ty: Type::Bool,
                        };
                    }
                    (Some(test), Some(values.clone()), None)
                }
                Pattern::Bool(b) => {
                    if sty != Type::Bool {
                        return Err(type_err(arm.pos, format!("bool pattern cannot match a {} value", self.tn(sty))));
                    }
                    let lit = TE {
                        e: TExpr::Bool(*b),
                        ty: Type::Bool,
                    };
                    (
                        Some(TE {
                            e: TExpr::Bin(BinOp::Eq, Box::new(get()), Box::new(lit)),
                            ty: Type::Bool,
                        }),
                        Some(vec![*b as i64]),
                        None,
                    )
                }
                Pattern::Adt(name, _) => return Err(type_err(arm.pos,
                    format!("ADT pattern '{name}' cannot match a {}", self.tn(sty)))),
                Pattern::Variant(en, var) => {
                    let ev = self.enum_value(en, var, arm.pos, arm.pos)?;
                    if ev.ty != sty {
                        return Err(type_err(
                            arm.pos,
                            format!(
                                "pattern {en}.{var} has type {} but the subject has type {}",
                                self.tn(ev.ty),
                                self.tn(sty)
                            ),
                        ));
                    }
                    let ord = match ev.e {
                        TExpr::EnumVal(o) => o as i64,
                        _ => unreachable!("enum_value yields an ordinal"),
                    };
                    (
                        Some(TE {
                            e: TExpr::Bin(BinOp::Eq, Box::new(get()), Box::new(ev)),
                            ty: Type::Bool,
                        }),
                        Some(vec![ord]),
                        None,
                    )
                }
            };
            if let Some(keys) = &keys {
                if keys.iter().all(|k| seen.contains(k)) {
                    return Err(Diagnostic::new(
                        arm.pos,
                        "E_MATCH",
                        format!(
                            "unreachable match arm {}: an earlier arm already matches every value accepted by it",
                            i + 1
                        ),
                    ));
                }
            }
            self.scopes.push(Vec::new());
            let r = (|| -> R<(TE, Vec<TStmt>)> {
                let mut body = Vec::new();
                let mut alias_slot = None;
                if let Some((n, rebind)) = alias {
                    let slot = self.declare(n, sty, false, arm.pos)?;
                    alias_slot = Some((slot, rebind));
                    let assignment = TStmt::Set(slot, get());
                    if arm.guard.is_some() { match_setup.push(assignment); }
                    else { body.push(assignment); }
                }
                if let Some(n) = bind {
                    let slot = self.declare(n, sty, false, arm.pos)?;
                    let assignment = TStmt::Set(slot, get());
                    if arm.guard.is_some() {
                        // Guard reads the scalar binding before entering its arm.
                        match_setup.push(assignment);
                    } else {
                        body.push(assignment);
                    }
                }
                let guard = match &arm.guard {
                    Some(g) => Some(self.cond(g, "match guard")?),
                    None => None,
                };
                // Guards see fixed slots; only the selected body may reassign.
                if let Some((slot, true)) = alias_slot {
                    let local = self.scopes.last_mut().unwrap().iter_mut().find(|l| l.slot == slot).expect("alias local exists");
                    local.mutable = true;
                }
                let at_arm = self.moved.clone();
                body.extend(self.stmts(&arm.body)?);
                if !returns(&body) {
                    after.extend(self.moved.iter().copied());
                }
                self.moved = at_arm;
                let truth = TE {
                    e: TExpr::Bool(true),
                    ty: Type::Bool,
                };
                let cond = match (test, guard) {
                    (None, None) => truth,
                    (Some(t), None) => t,
                    (None, Some(g)) => g,
                    // the guard must not run when the pattern fails
                    (Some(t), Some(g)) => TE {
                        e: TExpr::Ternary(
                            Box::new(t),
                            Box::new(g),
                            Box::new(TE {
                                e: TExpr::Bool(false),
                                ty: Type::Bool,
                            }),
                        ),
                        ty: Type::Bool,
                    },
                };
                Ok((cond, body))
            })();
            self.scopes.pop();
            let (cond, body) = r?;
            if arm.guard.is_none() {
                match keys {
                    Some(keys) => {
                        seen.extend(keys);
                        if seen.len() == variants {
                            covered = true;
                        }
                    }
                    None => covered = true,
                }
            }
            out.push((cond, body));
        }
        if !covered {
            return Err(Diagnostic::new(
                pos,
                "E_MATCH",
                format!(
                    "non-exhaustive match for {}; add an unguarded 'on _ -> {{ ... }}' arm or cover every provable case",
                    self.tn(sty)
                ),
            ));
        }
        self.moved = after;
        match_setup.push(TStmt::If(out, Some(vec![TStmt::Unreachable])));
        Ok(TStmt::Block(match_setup))
    }


    /// Resolve approval using the static carrier type, not payload
    /// truthiness or integer/boolean coercion. Use the ordinary match
    /// predicate and payload binding path, so inactive payloads are unread.
    fn conditional_approval(sty: Type, binding: &str,
        selectors: Option<&(Vec<i64>, Vec<bool>)>, pos: Pos) -> R<(Pattern, Option<Expr>)> {
        let var = || Expr { kind: ExprKind::Var(binding.to_owned()), pos };
        let int = |n: i64| {
            let magnitude = if n == i64::MIN { None } else { Some(n.unsigned_abs()) };
            let literal = Expr { kind: ExprKind::Int(magnitude), pos };
            if n < 0 {
                Expr { kind: ExprKind::Unary(UnOp::Neg, Box::new(literal)), pos }
            } else { literal }
        };
        let boolean = |b| Expr { kind: ExprKind::Bool(b), pos };
        let compare = |op, rhs| Expr {
            kind: ExprKind::Binary(op, Box::new(var()), Box::new(rhs)), pos
        };
        let scalar = |guard| Ok((Pattern::Bind(binding.to_owned()), Some(guard)));
        if let Some((ints, bools)) = selectors {
            let literals: Vec<Expr> = match sty {
                Type::Int if !ints.is_empty() && bools.is_empty() =>
                    ints.iter().map(|n| int(*n)).collect(),
                Type::Bool if !bools.is_empty() && ints.is_empty() =>
                    bools.iter().map(|b| boolean(*b)).collect(),
                _ => return Err(type_err(pos,
                    "conditional return selectors must match the exact static scalar operand type")),
            };
            // A balanced reduction is unnecessary at the bounded 64-item
            // selector limit; every comparison reads the same typed local.
            // Build the guard as a balanced tree to keep checker depth small.
            let mut layer: Vec<Expr> = literals.into_iter().map(|v| compare(BinOp::Eq, v)).collect();
            while layer.len() > 1 {
                let mut next = Vec::new();
                let mut items = layer.into_iter();
                while let Some(a) = items.next() {
                    next.push(if let Some(b) = items.next() {
                        Expr { kind: ExprKind::Binary(BinOp::Or, Box::new(a), Box::new(b)), pos }
                    } else { a });
                }
                layer = next;
            }
            return scalar(layer.pop().expect("nonempty checked selector set"));
        }
        match sty {
            Type::Bool => scalar(var()),
            Type::Int => scalar(compare(BinOp::Ne, int(0))),
            Type::OptionInt | Type::OptionResultIntStr =>
                Ok((Pattern::Adt("Some".into(), Some(binding.into())), None)),
            Type::ResultIntStr | Type::SendResult =>
                Ok((Pattern::Adt("Ok".into(), Some(binding.into())), None)),
            _ => Err(type_err(pos, "conditional return requires bool, int or an admitted Option/Result carrier")),
        }
    }

    /// Check a concrete tagged ADT match. Only v1 profiles are admitted:
    /// Option<int> and Result<int,string>. Each variant has a unique tag;
    /// the payload read occurs only inside its matching guarded arm.
    fn match_adt(&mut self, subj: TE, arms: &[MatchArm], pos: Pos) -> R<TStmt> {
        let sty = subj.ty;
        let tmp = self.temp(sty, pos)?;
        let get = || TE { e: TExpr::Local(tmp), ty: sty };
        let mut seen: BTreeSet<i64> = BTreeSet::new();
        let mut covered = false;
        // A value-returning exhaustive match is a definite function exit.
        // Non-returning statement matches must retain normal continuation.
        let mut all_exiting = true;
        // A previous arm's successful body must suppress every later arm.
        // Keep dispatch linear in the number of cases; do not hoist payload
        // reads for later candidates ahead of first-match selection.
        let selected = self.temp(Type::Bool, pos)?;
        let not_selected = || TE {
            e: TExpr::Not(Box::new(TE {
                e: TExpr::Local(selected),
                ty: Type::Bool,
            })),
            ty: Type::Bool,
        };
        let mut out = vec![
            TStmt::Set(tmp, subj),
            TStmt::Set(selected, TE { e: TExpr::Bool(false), ty: Type::Bool }),
        ];
        let mut after: BTreeSet<u32> = BTreeSet::new();
        for (i, arm) in arms.iter().enumerate() {
            if covered {
                return Err(Diagnostic::new(arm.pos, "E_MATCH",
                    format!("unreachable match arm {}: prior arms cover every variant", i + 1)));
            }
            let (key, payload_name, payload_ty) = match &arm.pattern {
                Pattern::Alias { .. } => return Err(Diagnostic::new(arm.pos, "E_UNSUPPORTED", "whole ADT aliases require checked ownership")),
                Pattern::Wild => (None, None, None),
                Pattern::Bind(n) => (None, Some(n.as_str()), Some(sty)),
                Pattern::Adt(name, bind) => {
                    let (tag, needed) = match (sty, name.as_str()) {
                        (Type::ResultIntStr, "Ok") => (0, Some(Type::Int)),
                        (Type::ResultIntStr, "Err") => (1, Some(Type::Str)),
                        (Type::SendResult, "Ok") => (0, Some(Type::SendAck)),
                        (Type::SendResult, "Err") => (1, Some(Type::SendError)),
                        (Type::OptionInt, "None") => (0, None),
                        (Type::OptionInt, "Some") => (1, Some(Type::Int)),
                        (Type::OptionResultIntStr, "None") => (0, None),
                        (Type::OptionResultIntStr, "Some") => (1, Some(Type::ResultIntStr)),
                        _ => return Err(type_err(arm.pos,
                            format!("variant '{name}' is not part of {}", self.tn(sty)))),
                    };
                    // A tagged variant can be tested without extracting its
                    // payload: Ok() / Err() / Some() and their (_) spellings.
                    // Only *binding* a non-existent payload is an arity error.
                    // No implicit 'value' or 'error' local is manufactured.
                    if needed.is_none() && bind.is_some() {
                        return Err(Diagnostic::new(arm.pos, "E_ARITY",
                            format!("pattern '{name}' has no payload to bind")));
                    }
                    (Some(tag), bind.as_deref(), needed)
                }
                _ => return Err(type_err(arm.pos,
                    format!("pattern is not a variant of {}", self.tn(sty)))),
            };
            if key.is_some_and(|tag| seen.contains(&tag)) {
                return Err(Diagnostic::new(arm.pos, "E_MATCH",
                    format!("unreachable match arm {}: variant already covered", i + 1)));
            }
            let test = key.map(|tag| {
                if sty == Type::SendResult { return send_accepted(get(), tag == 0); }
                TE { e: TExpr::AdtIs { obj: Box::new(get()), tag: tag as u32 }, ty: Type::Bool }
            });
            self.scopes.push(Vec::new());
            let r = (|| -> R<(TE, Vec<TStmt>)> {
                let mut candidate_body = Vec::new();
                if let Some(name) = payload_name {
                    let ty = payload_ty.expect("the pattern binds a value");
                    let slot = self.declare(name, ty, false, arm.pos)?;
                    let value = if key.is_none() {
                        get()
                    } else if sty == Type::SendResult {
                        TE { ty, ..get() }
                    } else {
                        TE { e: TExpr::AdtPayload(Box::new(get())), ty }
                    };
                    // Binding takes place only when this candidate is reached
                    // and its variant was confirmed by the outer If. Guarded
                    // values must be available *before* the guard is called.
                    candidate_body.push(TStmt::Set(slot, value));
                }
                let guard = match &arm.guard {
                    Some(g) => Some(self.cond(g, "match guard")?),
                    None => None,
                };
                let at_arm = self.moved.clone();
                let checked_body = self.stmts(&arm.body)?;
                let exits = returns(&checked_body);
                all_exiting &= exits;
                if !exits {
                    after.extend(self.moved.iter().copied());
                }
                self.moved = at_arm;
                let mut chosen_body = vec![TStmt::Set(selected, TE {
                    e: TExpr::Bool(true),
                    ty: Type::Bool,
                })];
                chosen_body.extend(checked_body);
                if let Some(g) = guard {
                    // A failed guard leaves 'selected' false so the next arm
                    // is tried. A successful guard selects before entering a
                    // possibly non-returning body.
                    candidate_body.push(TStmt::If(vec![(g, chosen_body)], None));
                } else {
                    candidate_body.extend(chosen_body);
                }
                let cond = match test {
                    None => not_selected(),
                    Some(tag_test) => TE {
                        e: TExpr::Ternary(
                            Box::new(not_selected()),
                            Box::new(tag_test),
                            Box::new(TE { e: TExpr::Bool(false), ty: Type::Bool }),
                        ),
                        ty: Type::Bool,
                    },
                };
                Ok((cond, candidate_body))
            })();
            self.scopes.pop();
            let (cond, body) = r?;
            if arm.guard.is_none() {
                match key {
                    Some(k) => {
                        seen.insert(k);
                        if seen.len() == 2 { covered = true; }
                    }
                    None => covered = true,
                }
            }
            out.push(TStmt::If(vec![(cond, body)], None));
        }
        if !covered {
            return Err(Diagnostic::new(pos, "E_MATCH",
                format!("non-exhaustive match for {}; cover both variants or use on _", self.tn(sty))));
        }
        self.moved = after;
        // The static exhaustiveness proof guarantees selection.  When
        // every chosen arm definitely exits, reaching the end is impossible,
        // and the unconditional trap also preserves the function-level
        // definite-return proof.  Otherwise, successful statement arms must
        // continue after the match; trap only if no arm was selected.
        if all_exiting {
            out.push(TStmt::Unreachable);
        } else {
            out.push(TStmt::If(
                vec![(not_selected(), vec![TStmt::Unreachable])],
                None,
            ));
        }
        Ok(TStmt::Block(out))
    }

    /// `s.field = value` through the state loan of a `handle_state` guard.
    fn state_assign(&mut self, state: &str, field: &str, value: &Expr, pos: Pos) -> R<TStmt> {
        if self.guard != Some(true) {
            return Err(Diagnostic::new(pos, "E_READONLY",
                format!("critical-read cannot change '{state}.{field}'; use handle_state(critical-write ...)")));
        }
        let f = self.state_field(field, pos)?;
        let (global, ty, mode) = (f.slot, f.ty, f.mode);
        if !matches!(mode, FieldMode::ActorState | FieldMode::ActorStart) {
            return Err(Diagnostic::new(pos, "E_IMMUTABLE",
                format!("actor field '{field}' is not declared with 'let' and cannot be reassigned")));
        }
        let v = self.value(value)?;
        if v.ty != ty {
            return Err(type_err(value.pos,
                format!("cannot assign {} to field '{field}' of type {}", self.tn(v.ty), self.tn(ty))));
        }
        Ok(TStmt::GlobalSet(global, v))
    }

    fn field_assign(&mut self, target: &Expr, field: &str, value: &Expr, pos: Pos) -> R<TStmt> {
        if let ExprKind::Var(state) = &target.kind {
            if self.lookup(state).is_some_and(|l| l.state) {
                return self.state_assign(state, field, value, pos);
            }
        }
        // All descendants of one immediate root field share its identity
        // group. A unique subtree may write scalar slots or replace an inner
        // writable slot with a fresh closed tree along a mutable public path.
        if matches!(target.kind, ExprKind::Member(..)) {
            let mut members = Vec::new();
            let mut base = target;
            while let ExprKind::Member(parent, member) = &base.kind {
                members.push(member.as_str());
                base = parent;
            }
            if let ExprKind::Var(name) = &base.kind {
                if let Some((root, Type::Class(ci), mutable)) = self.lookup(name).map(|l| (l.slot, l.ty, l.mutable)) {
                    let mut current = ci;
                    let mut obj = TE { e: TExpr::Local(root), ty: Type::Class(ci) };
                    let mut top_offset = None;
                    let mut proven = true;
                    for member in members.into_iter().rev() {
                        let Some(edge) = self.g.classes[current as usize].fields.iter().find(|f| f.name == member) else { proven = false; break; };
                        let Type::Class(child) = edge.ty else { proven = false; break; };
                        if !edge.referent_mutable || !self.g.classes[child as usize].closed_copy_tree {
                            proven = false; break;
                        }
                        if !edge.public {
                            return Err(Diagnostic::new(pos, "E_PRIVATE", "private nested path"));
                        }
                        top_offset.get_or_insert(edge.slot);
                        obj = TE { e: TExpr::FieldGet { obj: Box::new(obj), offset: edge.slot }, ty: Type::Class(child) };
                        current = child;
                    }
                    if let Some(edge_offset) = top_offset.filter(|_| proven) {
                        if !self.nested_linear || self.owner != Owner::TopLevel || !mutable ||
                            !self.fresh_copy_roots.contains(&root) || self.moved.contains(&root) ||
                            !self.nested_unique(root, edge_offset) {
                            return Err(Diagnostic::new(pos, "E_COPY_READONLY", "nested referent has no independent write authority"));
                        }
                        let f = self.g.classes[current as usize].fields.iter().find(|f| f.name == field).ok_or_else(||
                            Diagnostic::new(pos, "E_UNBOUND", "unknown nested field"))?;
                        if !f.public {
                            return Err(Diagnostic::new(pos, "E_PRIVATE", "private nested field"));
                        }
                        if f.mode != FieldMode::Constructor {
                            return Err(Diagnostic::new(pos, "E_IMMUTABLE", "fixed nested field"));
                        }
                        // The entire immediate subtree is uniquely held. A
                        // fresh same-type closed tree cannot introduce a
                        // sibling alias, so retain its existing group after
                        // replacing an inner slot. No existing reference,
                        // arbitrary factory, or constructor argument is
                        // accepted by this bounded profile.
                        let admitted_rhs = match f.ty {
                            Type::Int | Type::Bool | Type::Float | Type::Str | Type::Enum(_) =>
                                const_init(value),
                            Type::Class(child) => {
                                let leaf = &self.g.classes[child as usize];
                                f.referent_mutable && leaf.closed_copy_tree && matches!(&value.kind,
                                    ExprKind::New(name, args) if name == &leaf.name && args.is_empty())
                            }
                            _ => false,
                        };
                        if !admitted_rhs {
                            return Err(Diagnostic::new(pos, "E_COPY_UNPROVEN", "nested write requires a proven scalar RHS or fresh closed subtree"));
                        }
                        let (offset, ty) = (f.slot, f.ty);
                        let v = self.value(value)?;
                        if v.ty != ty { return Err(type_err(value.pos, "nested field assignment type mismatch")); }
                        if !self.nested_unique(root, edge_offset) || self.moved.contains(&root) {
                            return Err(Diagnostic::new(pos, "E_COPY_READONLY", "nested field RHS invalidated authority"));
                        }
                        return Ok(TStmt::FieldSet { obj, offset, ty, value: v });
                    }
                }
            }
        }
        if !matches!(target.kind, ExprKind::SelfRef) {
            // Closed flat class only. No general receiver-write or borrowing
            // authority; loops and all parameters/rebound owners fail closed.
            if self.owner == Owner::TopLevel && self.loops == 0 {
                if let ExprKind::Var(name) = &target.kind {
                    if let Some(local) = self.lookup(name) {
                        let (slot, ty, mutable) = (local.slot, local.ty, local.mutable);
                        if let Type::Class(ci) = ty {
                            if self.fresh_copy_roots.contains(&slot) && !self.moved.contains(&slot) {
                                if !mutable {
                                    return Err(Diagnostic::new(pos, "E_IMMUTABLE", "class root binding is read-only"));
                                }
                                let class = &self.g.classes[ci as usize];
                                let f = class.fields.iter().find(|f| f.name == field)
                                    .ok_or_else(|| Diagnostic::new(pos, "E_UNBOUND", "unknown class field"))?;
                                if !f.public {
                                    return Err(Diagnostic::new(pos, "E_PRIVATE", "private class field"));
                                }
                                if f.mode != FieldMode::Constructor {
                                    if matches!(f.ty, Type::Class(_)) && self.has_mutable_nested(Type::Class(ci)) {
                                        return Err(Diagnostic::new(pos, "E_COPY_READONLY_SLOT", "cannot replace fixed nested root field"));
                                    }
                                    return Err(Diagnostic::new(pos, "E_IMMUTABLE", "fixed class field"));
                                }
                                let (offset, fty) = (f.slot, f.ty);
                                let fresh_leaf = match fty {
                                    Type::Class(child) => {
                                        let leaf = &self.g.classes[child as usize];
                                        ((!f.referent_mutable && leaf.immutable_leaf) ||
                                            (self.nested_linear && f.referent_mutable && leaf.closed_copy_tree)) && fresh_nested_init(value, &leaf.name)
                                    }
                                    _ => false,
                                };
                                if !fresh_leaf && !matches!(fty, Type::Int | Type::Bool | Type::Float | Type::Str | Type::Enum(_)) {
                                    return Err(Diagnostic::new(pos, "E_COPY_UNPROVEN", "field requires a reference ownership proof"));
                                }
                                let v = self.value(value)?;
                                if v.ty != fty { return Err(type_err(value.pos, "field replacement type mismatch")); }
                                if !self.fresh_copy_roots.contains(&slot) || self.moved.contains(&slot) {
                                    return Err(Diagnostic::new(pos, "E_OWNERSHIP", "field owner moved while evaluating replacement"));
                                }
                                if fresh_leaf && matches!(fty, Type::Class(_)) && self.nested_linear {
                                    self.new_nested_group(slot, offset, pos)?;
                                }
                                return Ok(TStmt::FieldSet {
                                    obj: TE { e: TExpr::Local(slot), ty }, offset, ty: fty, value: v,
                                });
                            }
                        }
                    }
                }
            }
            return Err(Diagnostic::new(
                pos,
                "E_OWNERSHIP",
                "fields are assigned only through 'self' in a constructor or an actor method",
            ));
        }
        match self.owner {
            Owner::Class { c, ctor, is_static } => {
                if is_static {
                    return Err(Diagnostic::new(target.pos, "E_UNBOUND", "unknown name 'self'"));
                }
                let class = &self.g.classes[c as usize];
                let f = match class.fields.iter().find(|f| f.name == field) {
                    Some(f) => f,
                    None => {
                        return Err(Diagnostic::new(
                            pos,
                            "E_UNBOUND",
                            format!("class '{}' has no field '{field}'", class.name),
                        ))
                    }
                };
                let (offset, fty, mode) = (f.slot, f.ty, f.mode);
                if matches!(fty, Type::Class(_)) {
                    return Err(Diagnostic::new(pos, "E_COPY_UNPROVEN", "nested reference constructor reassignment is not admitted"));
                }
                if mode == FieldMode::Final || (mode == FieldMode::DeferredFinal && !ctor) {
                    return Err(Diagnostic::new(
                        pos,
                        "E_IMMUTABLE",
                        format!(
                            "field '{}.{field}' is immutable/final; cannot reassign fixed class field",
                            class.name
                        ),
                    ));
                }
                if !ctor && !self.mutable_method_receiver {
                    return Err(Diagnostic::new(
                        pos,
                        "E_OWNERSHIP",
                        format!("cannot mutate field '{field}' through read-only binding 'self'"),
                    ));
                }
                let v = self.value(value)?;
                if v.ty != fty {
                    return Err(type_err(
                        value.pos,
                        format!("cannot assign {} to field '{field}' of type {}", self.tn(v.ty), self.tn(fty)),
                    ));
                }
                Ok(TStmt::FieldSet {
                    obj: TE {
                        e: TExpr::Local(0),
                        ty: Type::Class(c),
                    },
                    offset,
                    ty: fty,
                    value: v,
                })
            }
            Owner::Actor { .. } => Err(direct_state(field, pos)),
            _ => Err(Diagnostic::new(target.pos, "E_UNBOUND", "unknown name 'self'")),
        }
    }

    /// Construct an ADT only where the full expected type is unambiguous.
    /// Neither Null nor a bare payload implicitly converts to an ADT.
    fn consume_expected(&mut self, e: &Expr, want: Type) -> R<TE> {
        let (variant, argument): (&str, Option<&Expr>) = match &e.kind {
            ExprKind::Call(name, args) if matches!(name.as_str(), "Ok" | "Err" | "Some") => {
                if args.len() != 1 {
                    return Err(Diagnostic::new(e.pos, "E_ARITY",
                        format!("{name} requires one payload argument, got {}", args.len())));
                }
                (name.as_str(), Some(&args[0]))
            }
            ExprKind::Var(name) if name == "None" => ("None", None),
            _ => return self.consume(e),
        };
        let (tag, payload_type) = match (want, variant) {
            (Type::ResultIntStr, "Ok") => (0, Some(Type::Int)),
            (Type::ResultIntStr, "Err") => (1, Some(Type::Str)),
            (Type::OptionInt, "None") => (0, None),
            (Type::OptionInt, "Some") => (1, Some(Type::Int)),
            (Type::OptionResultIntStr, "None") => (0, None),
            (Type::OptionResultIntStr, "Some") => (1, Some(Type::ResultIntStr)),
            _ => return Err(type_err(e.pos,
                format!("variant '{variant}' is not valid for {}", self.tn(want)))),
        };
        let payload = match (argument, payload_type) {
            (Some(arg), Some(ty)) => {
                // A nested Some(Ok(...)) or Some(Err(...)) carries the
                // expected inner Result type; constructors are contextual.
                let value = self.consume_expected(arg, ty)?;
                if value.ty != ty {
                    return Err(type_err(arg.pos,
                        format!("'{variant}' payload must be {}, found {}", self.tn(ty), self.tn(value.ty))));
                }
                Some(Box::new(value))
            }
            (None, None) => None,
            _ => unreachable!("variant arity checked above"),
        };
        let tmp = self.temp(want, e.pos)?;
        Ok(TE { e: TExpr::AdtNew { tag, payload, tmp }, ty: want })
    }

    /// An expression used as a value (not void).
    fn value(&mut self, e: &Expr) -> R<TE> {
        let v = self.expr(e)?;
        if matches!(v.ty, Type::Class(_)) && matches!(v.e, TExpr::FieldGet { .. }) {
            return Err(Diagnostic::new(e.pos, "E_BORROW", "nested reference projections cannot escape as owned handles"));
        }
        if v.ty == Type::Void {
            return Err(type_err(e.pos, "a void call has no value"));
        }
        Ok(v)
    }

    /// A value in an ownership-transferring position (binding initializer,
    /// assignment, argument, return): naming an object local moves it.
    fn consume(&mut self, e: &Expr) -> R<TE> {
        let v = self.value(e)?;
        // A string is immutable, but an owned result from a receiver loan
        // still needs an explicit snapshot. Ordinary comparisons use value().
        fn from_receiver(expr: &Expr) -> bool {
            match &expr.kind {
                ExprKind::Member(base, _) => {
                    let mut root = base.as_ref();
                    while let ExprKind::Member(parent, _) = &root.kind { root = parent; }
                    matches!(root.kind, ExprKind::SelfRef)
                }
                ExprKind::Ternary(_, left, right) => from_receiver(left) || from_receiver(right),
                _ => false,
            }
        }
        if v.ty == Type::Str && from_receiver(e) {
            return Err(Diagnostic::new(e.pos, "E_MOVE_FROM_BORROWED_FIELD",
                "owned string extraction from a borrowed field requires copy! on the field"));
        }
        if self.has_mutable_nested(v.ty) && !matches!(e.kind, ExprKind::New(..)) {
            return Err(Diagnostic::new(e.pos, "E_COPY_UNPROVEN", "mutable nested root cannot escape lexical identity tracking"));
        }
        if let (ExprKind::Var(name), TExpr::Local(slot), Type::Class(_)) = (&e.kind, &v.e, v.ty) {
            let slot = *slot;
            if self.loop_floors.last().is_some_and(|floor| slot < *floor) {
                return Err(Diagnostic::new(
                    e.pos,
                    "E_MOVED",
                    format!("cannot move '{name}' inside a loop: it is declared outside the loop"),
                ));
            }
            self.fresh_copy_roots.remove(&slot);
            self.moved.insert(slot);
        }
        Ok(v)
    }

    // These non-inlined helpers keep the per-level stack frame of the
    // recursively invoked expression checker bounded on the browser runner.
    #[inline(never)]
    fn trap_value(&mut self, inner: &Expr, pos: Pos) -> R<TE> {
        if self.owner != Owner::TopLevel {
            return Err(Diagnostic::new(pos, "E_UNSUPPORTED",
                "caller-side trap inside class/actor requires lifecycle integration"));
        }
        let value = self.consume(inner)?;
        let option_ty = match value.ty {
            Type::Int => Type::OptionInt,
            Type::ResultIntStr => Type::OptionResultIntStr,
            _ => return Err(Diagnostic::new(pos, "E_UNSUPPORTED_TYPE",
                format!("browser trap supports only int and Result<int,string> operands, found {}", self.tn(value.ty)))),
        };
        let value_tmp = self.temp(value.ty, pos)?;
        let some_tmp = self.temp(option_ty, pos)?;
        let none_tmp = self.temp(option_ty, pos)?;
        Ok(TE {
            e: TExpr::Trap { value: Box::new(value), value_tmp, some_tmp, none_tmp },
            ty: option_ty,
        })
    }

    #[inline(never)]
    fn guest_throw(&mut self, error: &Expr, pos: Pos) -> R<TStmt> {
        if self.owner != Owner::TopLevel {
            return Err(Diagnostic::new(pos, "E_UNSUPPORTED",
                "ordinary throw in class and actor methods needs supervisor/cleanup integration"));
        }
        let args = match &error.kind {
            ExprKind::Call(name, args) if name == "Error" => args,
            _ => return Err(type_err(error.pos,
                "throw requires an Error subclass; this browser slice admits only throw Error(message)")),
        };
        if args.len() != 1 {
            return Err(Diagnostic::new(error.pos, "E_ARITY",
                "Error(message) requires exactly one string argument"));
        }
        if self.g.names.contains_key("Error") || self.g.class("Error").is_some() {
            return Err(Diagnostic::new(error.pos, "E_RESERVED",
                "the guest Error constructor cannot be shadowed"));
        }
        let msg = self.value(&args[0])?;
        if msg.ty != Type::Str {
            return Err(type_err(args[0].pos, "Error(message) requires a string message"));
        }
        Ok(TStmt::Throw(msg))
    }

    fn expr(&mut self, e: &Expr) -> R<TE> {
        if self.guard.is_some() { self.guard_admits(e)?; }
        match &e.kind {
            ExprKind::Unary(UnOp::Neg, inner) if matches!(inner.kind, ExprKind::Int(None)) => Ok(TE {
                e: TExpr::I64(i64::MIN),
                ty: Type::Int,
            }),
            ExprKind::Unary(op, inner) => self.unary(*op, inner, e.pos),
            ExprKind::Trap(inner) => self.trap_value(inner, e.pos),
            ExprKind::Binary(op, l, r) => self.binary(*op, l, r, e.pos),
            ExprKind::Ternary(c, a, b) => self.ternary(c, a, b, e.pos),
            ExprKind::Propagate(inner) => {
                let value = self.consume(inner)?;
                let success_tag = match value.ty {
                    Type::ResultIntStr => 0,
                    Type::OptionInt => 1,
                    _ => return Err(type_err(e.pos,
                        format!("postfix '?' requires Option<int> or Result<int,string>, found {}", self.tn(value.ty)))),
                };
                if self.ret != value.ty {
                    return Err(type_err(e.pos,
                        format!("postfix '?' can propagate {} only from a function returning the same type; found {}", self.tn(value.ty), self.tn(self.ret))));
                }
                let tmp = self.temp(value.ty, e.pos)?;
                Ok(TE { e: TExpr::AdtPropagate {
                    source: Box::new(value), tmp, success_tag
                }, ty: Type::Int })
            }
            // receivers that are not names recurse; keep that path thin
            ExprKind::Member(base, name) if !matches!(base.kind, ExprKind::Var(_) | ExprKind::SelfRef) => {
                let obj = if matches!(base.kind, ExprKind::Member(..)) {
                    self.expr(base)?
                } else { self.value(base)? };
                self.member_on(obj, name, e.pos)
            }
            ExprKind::MethodCall(base, name, args) if matches!(base.kind, ExprKind::Member(..)) => {
                self.method_call(base, name, args, e.pos)
            }
            ExprKind::MethodCall(base, name, args) if !matches!(base.kind, ExprKind::Var(_) | ExprKind::SelfRef) => {
                let recv = self.value(base)?;
                self.method_on(recv, name, args, e.pos)
            }
            _ => self.expr_cold(e),
        }
    }

    #[inline(never)]
    fn unary(&mut self, op: UnOp, inner: &Expr, pos: Pos) -> R<TE> {
        let op = &op;
        Ok({
            let v = self.value(inner)?;
            match op {
                UnOp::Neg | UnOp::Plus if v.ty == Type::Float => {
                    if *op == UnOp::Plus {
                        v
                    } else {
                        TE {
                            e: TExpr::FNeg(Box::new(v)),
                            ty: Type::Float,
                        }
                    }
                }
                UnOp::Neg | UnOp::Plus => {
                    if v.ty != Type::Int {
                        return Err(type_err(
                            pos,
                            format!(
                                "unary '{}' needs an int or float operand, found {}",
                                if *op == UnOp::Neg { "-" } else { "+" },
                                self.tn(v.ty)
                            ),
                        ));
                    }
                    if *op == UnOp::Plus {
                        v
                    } else {
                        TE {
                            e: TExpr::Neg(Box::new(v)),
                            ty: Type::Int,
                        }
                    }
                }
                UnOp::Not => {
                    if v.ty != Type::Bool {
                        return Err(type_err(pos, format!("'!' needs a bool operand, found {}", self.tn(v.ty))));
                    }
                    TE {
                        e: TExpr::Not(Box::new(v)),
                        ty: Type::Bool,
                    }
                }
            }
        })
    }

    #[inline(never)]
    fn binary(&mut self, op: BinOp, l: &Expr, r: &Expr, pos: Pos) -> R<TE> {
        let op = &op;
        Ok({
            let a = self.value(l)?;
            let b = self.value(r)?;
            if (a.ty == Type::Str || b.ty == Type::Str) && !matches!(op, BinOp::Eq | BinOp::Ne) {
                let both = a.ty == Type::Str && b.ty == Type::Str;
                return match op {
                    // Java: '+' joins two strings; it never converts other operands
                    BinOp::Add if both => Ok(TE {
                        e: TExpr::Str(StrOp::Concat, Box::new(a), Some(Box::new(b))),
                        ty: Type::Str,
                    }),
                    // Java String.compareTo order
                    BinOp::Lt | BinOp::Le | BinOp::Gt | BinOp::Ge if both => Ok(TE {
                        e: TExpr::Bin(
                            *op,
                            Box::new(TE {
                                e: TExpr::Str(StrOp::Cmp, Box::new(a), Some(Box::new(b))),
                                ty: Type::Int,
                            }),
                            Box::new(TE {
                                e: TExpr::I64(0),
                                ty: Type::Int,
                            }),
                        ),
                        ty: Type::Bool,
                    }),
                    _ => Err(type_err(
                        pos,
                        format!(
                            "operator '{}' needs numeric operands (or two strings for '+' and comparisons), found {} and {}",
                            op.symbol(),
                            self.tn(a.ty),
                            self.tn(b.ty)
                        ),
                    )),
                };
            }
            if *op == BinOp::DivTrunc && (a.ty != Type::Int || b.ty != Type::Int) {
                return Err(type_err(pos, format!(
                    "Integer.div_trunc needs two int operands, found {} and {}", self.tn(a.ty), self.tn(b.ty))));
            }
            let numeric = |t: Type| matches!(t, Type::Int | Type::Float);
            if matches!(
                op,
                BinOp::Add | BinOp::Sub | BinOp::Mul | BinOp::Div | BinOp::DivTrunc | BinOp::Lt | BinOp::Le | BinOp::Gt | BinOp::Ge
            ) {
                if !numeric(a.ty) || !numeric(b.ty) {
                    return Err(type_err(
                        pos,
                        format!(
                            "operator '{}' needs int or float operands, found {} and {}",
                            op.symbol(),
                            self.tn(a.ty),
                            self.tn(b.ty)
                        ),
                    ));
                }
                // `/` always gives a float, so two ints widen like a mixed pair.
                if a.ty == Type::Int && b.ty == Type::Int && *op != BinOp::Div {
                    if *op == BinOp::DivTrunc {
                        // Signed quotient truncates toward zero. Admit only
                        // divisions proved incapable of a division-specific
                        // ordinary error until typed error edges are available.
                        let literal = |v: &TE| match &v.e {
                            TExpr::I64(n) => Some(*n),
                            TExpr::Neg(inner) => match &inner.e {
                                TExpr::I64(n) => n.checked_neg(),
                                _ => None,
                            },
                            _ => None,
                        };
                        let safe = match literal(&b) {
                            Some(0) => false,
                            None => matches!(&b.e, TExpr::Local(slot) if Some(*slot) == self.return_divisor),
                            Some(-1) => literal(&a).is_some_and(|n| n != i64::MIN),
                            Some(_) => true,
                        };
                        if !safe && !self.g.native_portable_provider_candidate {
                            if !self.dead_division_arm {
                                return Err(Diagnostic::new(pos, "E_UNSUPPORTED",
                                    "checked integer division requires a proven nonzero divisor and no MIN/-1 overflow, or typed ordinary-error lowering"));
                            }
                            // Operands have already been checked. Do not emit a
                            // potentially trapping divide even in the statically
                            // unreachable arm. Its value cannot be observed.
                            return Ok(TE { e: TExpr::I64(0), ty: Type::Int });
                        }
                    }
                } else {
                    // Java binary numeric promotion: an int operand widens to float.
                    let widen = |v: TE| -> TE {
                        if v.ty == Type::Int {
                            TE {
                                e: TExpr::IntToFloat(Box::new(v)),
                                ty: Type::Float,
                            }
                        } else {
                            v
                        }
                    };
                    let ty = if matches!(op, BinOp::Add | BinOp::Sub | BinOp::Mul | BinOp::Div) {
                        Type::Float
                    } else {
                        Type::Bool
                    };
                    return Ok(TE {
                        e: TExpr::Bin(*op, Box::new(widen(a)), Box::new(widen(b))),
                        ty,
                    });
                }
            }
            let ty = match op {
                BinOp::Add | BinOp::Sub | BinOp::Mul | BinOp::DivTrunc => Type::Int,
                BinOp::Div => Type::Float,
                BinOp::Lt | BinOp::Le | BinOp::Gt | BinOp::Ge => Type::Bool,
                BinOp::Eq | BinOp::Ne => {
                    if a.ty != b.ty {
                        return Err(type_err(
                            pos,
                            format!(
                                "'{}' operands must have the same type, found {} and {}",
                                op.symbol(),
                                self.tn(a.ty),
                                self.tn(b.ty)
                            ),
                        ));
                    }
                    if matches!(a.ty, Type::Class(_) | Type::ActorRef(_) | Type::OptionInt | Type::ResultIntStr | Type::OptionResultIntStr
                        | Type::SendResult | Type::SendAck | Type::SendError) {
                        return Err(Diagnostic::new(
                            pos,
                            "E_UNSUPPORTED",
                            "comparing object, actor or tagged ADT references is unsupported; pointer equality is not structural equality",
                        ));
                    }
                    if a.ty == Type::Str {
                        // strings compare by content (spec 17), never by reference
                        let eq = TE {
                            e: TExpr::Str(StrOp::Eq, Box::new(a), Some(Box::new(b))),
                            ty: Type::Bool,
                        };
                        return Ok(if *op == BinOp::Ne {
                            TE {
                                e: TExpr::Not(Box::new(eq)),
                                ty: Type::Bool,
                            }
                        } else {
                            eq
                        });
                    }
                    Type::Bool
                }
                BinOp::And | BinOp::Or => {
                    if a.ty != Type::Bool || b.ty != Type::Bool {
                        return Err(type_err(pos, format!("condition operator '{}' needs bool operands", op.symbol())));
                    }
                    Type::Bool
                }
            };
            TE {
                e: TExpr::Bin(*op, Box::new(a), Box::new(b)),
                ty,
            }
        })
    }

    fn ternary_arm(&mut self, expr: &Expr, untaken: bool) -> R<TE> {
        let previous = self.dead_division_arm;
        self.dead_division_arm = previous || untaken;
        let result = self.value(expr);
        self.dead_division_arm = previous;
        result
    }

    #[inline(never)]
    fn ternary(&mut self, c: &Expr, a: &Expr, b: &Expr, pos: Pos) -> R<TE> {
        Ok({
            let c = self.cond(c, "ternary")?;
            let a = self.ternary_arm(a, matches!(&c.e, TExpr::Bool(false)))?;
            let b = self.ternary_arm(b, matches!(&c.e, TExpr::Bool(true)))?;
            if a.ty != b.ty {
                return Err(type_err(
                    pos,
                    format!(
                        "ternary branches must have the same type, found {} and {}",
                        self.tn(a.ty),
                        self.tn(b.ty)
                    ),
                ));
            }
            if matches!(a.ty, Type::Class(_)) {
                return Err(Diagnostic::new(
                    pos,
                    "E_UNSUPPORTED",
                    "a ternary choosing between objects is not supported by the browser compiler yet",
                ));
            }
            let ty = a.ty;
            TE {
                e: TExpr::Ternary(Box::new(c), Box::new(a), Box::new(b)),
                ty,
            }
        })
    }

    /// Non-recursive and rarely deep expression forms, kept out of line so
    /// the recursive path through `expr` has a small stack frame (see
    /// parser::MAX_TREE_HEIGHT and examples/stackprobe.rs).
    #[inline(never)]
    fn expr_cold(&mut self, e: &Expr) -> R<TE> {
        let pos = e.pos;
        if let Owner::FieldInit { actor } = self.owner {
            if let ExprKind::Member(base, variant) = &e.kind {
                if let ExprKind::Var(n) = &base.kind {
                    if actor {
                        return Err(Diagnostic::new(
                            pos,
                            "E_UNSUPPORTED",
                            "actor field initializers must be int or bool constants",
                        ));
                    }
                    return self.enum_value(n, variant, base.pos, pos);
                }
            }
        }
        Ok(match &e.kind {
            ExprKind::Int(Some(v)) => TE {
                e: TExpr::I64(*v as i64),
                ty: Type::Int,
            },
            ExprKind::Int(None) => {
                return Err(Diagnostic::new(
                    pos,
                    "E_INTEGER_RANGE",
                    "integer literal does not fit in a signed 64-bit int",
                ))
            }
            ExprKind::Bool(b) => TE {
                e: TExpr::Bool(*b),
                ty: Type::Bool,
            },
            ExprKind::Float(bits) => TE {
                e: TExpr::F64(f64::from_bits(*bits)),
                ty: Type::Float,
            },
            ExprKind::Str(text) => {
                let (offset, len) = self.string(text, pos)?;
                TE {
                    e: TExpr::StrConst(offset, len),
                    ty: Type::Str,
                }
            }
            ExprKind::Var(name) if name == "None" => {
                return Err(type_err(pos, "None requires a contextual Option<int> type"))
            }
            ExprKind::Var(name) => match self.lookup(name) {
                Some(l) if l.state => {
                    return Err(Diagnostic::new(pos, "E_ESCAPE",
                        format!("the state loan '{name}' cannot be copied, captured or returned; read {name}.field")))
                }
                Some(l) if l.mail == START_VALUES => {
                    return Err(Diagnostic::new(pos, "E_INIT_TAKE",
                        format!("the starting values '{name}' as a value; read {name}.field")))
                }
                Some(l) if l.mail.is_some() => {
                    return Err(Diagnostic::new(
                        pos,
                        "E_UNSUPPORTED",
                        format!("the ActorMail envelope '{name}' as a value; read {name}.value or {name}.sequence"),
                    ))
                }
                Some(l) => {
                    if self.moved.contains(&l.slot) {
                        return Err(Diagnostic::new(pos, "E_MOVED", format!("use of moved value '{name}'")).moved_value_access());
                    }
                    TE {
                        e: TExpr::Local(l.slot),
                        ty: l.ty,
                    }
                }
                None if self.g.names.contains_key(name) => {
                    return Err(Diagnostic::new(
                        pos,
                        "E_UNSUPPORTED",
                        "functions as values are not supported by the browser compiler yet",
                    ))
                }
                None if self.g.class(name).is_some() || self.g.enum_(name).is_some() || self.g.actor(name).is_some() => {
                    return Err(Diagnostic::new(
                        pos,
                        "E_UNSUPPORTED",
                        format!("the type name '{name}' is not a value"),
                    ))
                }
                None => return Err(Diagnostic::unresolved_value(pos, name)),
            },
            ExprKind::Unary(..) | ExprKind::Trap(..) | ExprKind::Binary(..) | ExprKind::Ternary(..)
            | ExprKind::Propagate(..) => unreachable!("handled by expr"),
            ExprKind::Call(name, _) if matches!(name.as_str(), "Ok" | "Err" | "Some" | "None") =>
                return Err(type_err(pos, format!("'{name}' requires a contextual Result/Option type"))),
            ExprKind::InlineTask { declared, prelude, result } => {
                // A lexical scope within the caller; no child TaskId/Future is made.
                // The parser has already restricted this v1 admission to pure
                // scalar statements without suspensions, cleanup or early exits.
                self.scopes.push(Vec::new());
                let checked = (|| -> R<TE> {
                    let body = self.stmts(prelude)?;
                    if !Self::pure_inline_scalar_body(&body) {
                        return Err(Diagnostic::new(pos, "E_UNSUPPORTED",
                            "inline task body cannot capture or move non-scalar owners"));
                    }
                    let value = match result {
                        Some(expr) => Some(Box::new(self.value(expr)?)),
                        None => None,
                    };
                    let actual = value.as_ref().map_or(Type::Void, |v| v.ty);
                    if !matches!(actual, Type::Int | Type::Bool | Type::Void)
                        || value.as_ref().is_some_and(|v| !Self::pure_inline_scalar_value(v)) {
                        return Err(Diagnostic::new(pos, "E_UNSUPPORTED",
                            "inline task currently admits only int, bool or void results"));
                    }
                    if let Some(ty) = declared {
                        let expected = self.resolve(*ty, pos)?;
                        if actual != expected {
                            return Err(Diagnostic::new(pos, "E_TASK_RETURN_TYPE",
                                format!("sync task declared {} but returns {}",
                                    self.tn(expected), self.tn(actual))));
                        }
                    }
                    Ok(TE { e: TExpr::InlineTask { body, value }, ty: actual })
                })();
                self.scopes.pop();
                checked?
            },
            ExprKind::HandleState { write, state, body, result } =>
                self.handle_state(*write, state, body, result.as_deref(), pos)?,
            ExprKind::Call(name, args) => self.call(name, args, pos)?,
            ExprKind::SelfRef => {
                return Err(match self.owner {
                    Owner::Class { is_static: false, .. } | Owner::Actor { .. } => Diagnostic::new(
                        pos,
                        "E_UNSUPPORTED",
                        "'self' as a value is not supported by the browser compiler yet; use self.field or self.method()",
                    ),
                    _ => Diagnostic::new(pos, "E_UNBOUND", "unknown name 'self'"),
                })
            }
            ExprKind::New(class, args) => self.new_object(class, args, pos)?,
            ExprKind::Spawn(actor, values) => {
                if matches!(self.owner, Owner::FieldInit { .. }) {
                    return Err(Diagnostic::new(pos, "E_UNSUPPORTED", "spawn in a field initializer"));
                }
                let a = match self.g.actor(actor) {
                    Some(a) => a,
                    None if self.g.class(actor).is_some() => {
                        return Err(type_err(
                            pos,
                            format!("'{actor}' is a class; create instances with new {actor}(...)"),
                        ))
                    }
                    None => return Err(Diagnostic::new(pos, "E_UNBOUND", format!("unknown actor '{actor}'"))),
                };
                let values = self.start_values(a, values, pos)?;
                self.imports.push(Import::ActorSpawn);
                TE {
                    e: TExpr::Spawn(a, values),
                    ty: Type::ActorRef(a),
                }
            }
            ExprKind::Member(base, name) => self.member(base, name, pos)?,
            ExprKind::MethodCall(base, name, args) => self.method_call(base, name, args, pos)?,
        })
    }

    fn enum_value(&mut self, enum_name: &str, variant: &str, base_pos: Pos, pos: Pos) -> R<TE> {
        let ei = match self.g.enum_(enum_name) {
            Some(e) => e,
            None => {
                return Err(Diagnostic::new(
                    base_pos,
                    "E_UNSUPPORTED",
                    format!("field initializers may only read enum variants; '{enum_name}' is not an enum"),
                ))
            }
        };
        let decl = &self.g.enums[ei as usize];
        match decl.variants.iter().position(|(v, _)| v == variant) {
            Some(i) => Ok(TE {
                e: TExpr::EnumVal(i as u32),
                ty: Type::Enum(ei),
            }),
            None => Err(Diagnostic::new(
                pos,
                "E_UNBOUND",
                format!("enum '{}' has no variant '{variant}'", decl.name),
            )),
        }
    }

    fn new_object(&mut self, class: &str, args: &[Expr], pos: Pos) -> R<TE> {
        if let Some(me) = self.actor_name() {
            return Err(isolation(pos, me, "sibling class", class));
        }
        if matches!(self.owner, Owner::FieldInit { .. }) {
            return Err(Diagnostic::new(pos, "E_UNSUPPORTED", "'new' in a field initializer"));
        }
        let ci = match self.g.class(class) {
            Some(c) => c,
            None if self.g.actor(class).is_some() => {
                return Err(type_err(pos, format!("'{class}' is an actor; start it with spawn {class}()")))
            }
            None => return Err(Diagnostic::new(pos, "E_UNBOUND", format!("unknown class '{class}'"))),
        };
        let info = &self.g.classes[ci as usize];
        if args.len() != info.ctor_params.len() {
            return Err(Diagnostic::new(
                pos,
                "E_ARITY",
                format!(
                    "constructor for {class} expects {} argument(s), got {}",
                    info.ctor_params.len(),
                    args.len()
                ),
            ));
        }
        let (idx, params) = (info.new_idx, info.ctor_params.clone());
        let targs = self.args(&format!("{class} constructor"), args, &params)?;
        Ok(TE {
            e: TExpr::Call(idx, targs),
            ty: Type::Class(ci),
        })
    }

    /// Check arguments against parameter types; object arguments move.
    /// Exclusive call loan on a verified immediate or transitive subtree.
    /// Single argument, no user call during projection, no escape in the
    /// callee. Do not give general value()/consume() a class field handle.
    fn exclusive_nested_arg(&mut self, arg: &Expr, want: Type) -> R<TE> {
        let ExprKind::Call(marker, inner) = &arg.kind else {
            return Err(Diagnostic::new(arg.pos, "E_BORROW", "a mut parameter needs borrow! at the call"));
        };
        if marker != "$mut_arg" || inner.len() != 1 {
            return Err(Diagnostic::new(arg.pos, "E_BORROW", "a mut parameter needs borrow! at the call"));
        }
        let mut path = Vec::new();
        let mut base = &inner[0];
        while let ExprKind::Member(parent, member) = &base.kind {
            path.push(member.as_str());
            base = parent;
        }
        let ExprKind::Var(name) = &base.kind else {
            return Err(Diagnostic::new(arg.pos, "E_COPY_UNPROVEN", "exclusive argument requires a named lexical root"));
        };
        let Some((root, Type::Class(ci), mutable)) = self.lookup(name).map(|l| (l.slot,l.ty,l.mutable)) else {
            return Err(Diagnostic::new(arg.pos, "E_COPY_UNPROVEN", "exclusive argument requires a class root"));
        };
        if !self.nested_linear || self.owner != Owner::TopLevel || !mutable ||
            !self.fresh_copy_roots.contains(&root) || self.moved.contains(&root) {
            return Err(Diagnostic::new(arg.pos, "E_COPY_READONLY", "exclusive argument has no independent write authority"));
        }
        let mut obj = TE { e: TExpr::Local(root), ty: Type::Class(ci) };
        let mut current = ci;
        let mut first = true;
        for member in path.into_iter().rev() {
            let edge = self.g.classes[current as usize].fields.iter().find(|f| f.name == member)
                .ok_or_else(|| Diagnostic::new(arg.pos, "E_UNBOUND", "unknown exclusive projection"))?;
            let Type::Class(child) = edge.ty else { return Err(type_err(arg.pos, "exclusive projection requires class field")); };
            if !edge.public {
                return Err(Diagnostic::new(arg.pos, "E_PRIVATE", "private exclusive projection"));
            }
            if !edge.referent_mutable || !self.g.classes[child as usize].closed_copy_tree ||
                (first && !self.nested_unique(root, edge.slot)) {
                return Err(Diagnostic::new(arg.pos, "E_COPY_READONLY", "exclusive argument is a shared or read-only descendant"));
            }
            first = false;
            obj = TE { e: TExpr::FieldGet { obj: Box::new(obj), offset: edge.slot }, ty: Type::Class(child) };
            current = child;
        }
        if obj.ty != want { return Err(type_err(arg.pos, "exclusive argument type mismatch")); }
        Ok(obj)
    }

    fn args(&mut self, callee: &str, args: &[Expr], params: &[Type]) -> R<Vec<TE>> {
        let mut out = Vec::new();
        for (i, (a, want)) in args.iter().zip(params).enumerate() {
            let v = if self.g.native_readonly_candidate && matches!(*want, Type::Class(_)) {
                if !matches!(&a.kind, ExprKind::Var(_)) {
                    return Err(Diagnostic::new(a.pos, "E_BORROW", "native readonly candidate needs a named local class argument"));
                }
                self.value(a)?
            } else {
                self.consume_expected(a, *want)?
            };
            if v.ty != *want {
                return Err(type_err(
                    a.pos,
                    format!(
                        "argument {} of '{callee}' has type {} but expected {}",
                        i + 1,
                        self.tn(v.ty),
                        self.tn(*want)
                    ),
                ));
            }
            out.push(v);
        }
        Ok(out)
    }

    fn arity(&self, callee: &str, want: usize, got: usize, pos: Pos) -> R<()> {
        if want != got {
            return Err(Diagnostic::new(
                pos,
                "E_ARITY",
                format!("call arity mismatch: '{callee}' takes {want} argument(s), found {got}"),
            ));
        }
        Ok(())
    }

    /// The class whose private members the current code may use.
    fn inside_class(&self) -> Option<u32> {
        match self.owner {
            Owner::Class { c, .. } => Some(c),
            _ => None,
        }
    }

    /// Check one `handle_state` guard. It lowers to the plain field reads and
    /// writes it contains: a turn of this actor never overlaps another, so no
    /// lock is needed. Nothing that could start other guest code, suspend or
    /// leave the guard early is admitted.
    #[inline(never)]
    fn handle_state(&mut self, write: bool, state: &str, body: &[Stmt], result: Option<&Expr>, pos: Pos) -> R<TE> {
        if !matches!(self.owner, Owner::Actor { .. }) {
            return Err(Diagnostic::new(pos, "E_SEALED", "handle_state is available only inside an actor"));
        }
        if self.lookup(state).is_some() {
            return Err(Diagnostic::new(pos, "E_SEALED",
                format!("handle_state must bind a distinct state name; '{state}' is already declared")));
        }
        self.scopes.push(vec![Local {
            name: state.to_string(), slot: u32::MAX, ty: Type::Void, mutable: false, mail: None, state: true,
        }]);
        self.guard = Some(write);
        // `break` and `continue` may not leave the guard for an outer loop.
        let loops = std::mem::replace(&mut self.loops, 0);
        let checked = (|| {
            self.scopes.push(Vec::new());
            let body = self.stmts(body);
            let value = match (&body, result) {
                (Ok(_), Some(e)) => self.value(e).map(Some),
                _ => Ok(None),
            };
            self.scopes.pop();
            Ok((body?, value?))
        })();
        self.guard = None;
        self.loops = loops;
        self.scopes.pop();
        let (body, value) = checked?;
        Ok(match value {
            Some(value) if body.is_empty() => value,
            value => {
                let ty = value.as_ref().map_or(Type::Void, |v| v.ty);
                if !matches!(ty, Type::Int | Type::Bool | Type::Void) {
                    return Err(Diagnostic::new(pos, "E_UNSUPPORTED",
                        "a handle_state block currently returns only int or bool"));
                }
                TE { e: TExpr::InlineTask { body, value: value.map(Box::new) }, ty }
            }
        })
    }

    /// Calls and other effects refused while the state is on loan.
    fn guard_admits(&self, e: &Expr) -> R<()> {
        let (code, what) = match &e.kind {
            ExprKind::HandleState { .. } => ("E_BORROW", "a nested handle_state"),
            ExprKind::Spawn(..) => ("E_BORROW", "spawn"),
            ExprKind::MethodCall(base, ..) if matches!(base.kind, ExprKind::SelfRef) =>
                ("E_BORROW", "a call to the actor's own methods"),
            ExprKind::Call(name, _) if matches!(name.as_str(), "And" | "Or" | "Xor") => return Ok(()),
            ExprKind::MethodCall(base, name, _) if name == "div_trunc"
                && matches!(&base.kind, ExprKind::Var(n) if n == "Integer" && self.lookup(n).is_none()) => return Ok(()),
            ExprKind::Call(..) | ExprKind::MethodCall(..) | ExprKind::New(..) => ("E_UNSUPPORTED_CRITICAL", "a call"),
            ExprKind::Propagate(_) | ExprKind::Trap(_) => ("E_UNSUPPORTED_CRITICAL", "an early exit"),
            _ => return Ok(()),
        };
        Err(Diagnostic::new(e.pos, code, format!("{what} is not allowed inside handle_state; do it before or after the guard")))
    }

    /// The values of `spawn A() with { init { ... } }`, in source order.
    fn start_values(&mut self, a: u32, given: &[StartValue], pos: Pos) -> R<Vec<(u32, TE)>> {
        let g = self.g;
        let actor = &g.actors[a as usize];
        let mut values = Vec::new();
        for v in given {
            let index = actor.values.iter().position(|n| *n == v.name).ok_or_else(|| Diagnostic::new(
                v.pos, "E_INIT_UNKNOWN", format!("init of actor '{}' declares no '{}'", actor.name, v.name)))?;
            let value = self.value(&v.value)?;
            if value.ty != Type::Int {
                return Err(Diagnostic::new(v.value.pos, "E_INIT_TYPE",
                    format!("the starting value '{}' is an int, not {}", v.name, self.tn(value.ty))));
            }
            values.push((index as u32, value));
        }
        if let Some(missing) = actor.values.iter().find(|n| !given.iter().any(|v| v.name == **n)) {
            return Err(Diagnostic::new(pos, "E_INIT_MISSING",
                format!("spawn {}() needs the starting value '{missing}': spawn {}() with {{ init {{ {missing} = ...; }} }}", actor.name, actor.name)));
        }
        if !values.is_empty() {
            self.imports.push(Import::ActorInitPut);
        }
        Ok(values)
    }

    /// Field `name` of the actor being checked.
    fn state_field(&self, name: &str, pos: Pos) -> R<&FieldInfo> {
        let Owner::Actor { a } = self.owner else { unreachable!("a state loan exists only in an actor") };
        let actor = &self.g.actors[a as usize];
        actor.fields.iter().find(|f| f.name == name).ok_or_else(|| Diagnostic::new(
            pos, "E_UNBOUND", format!("actor '{}' has no field '{name}'", actor.name)))
    }

    fn member(&mut self, base: &Expr, name: &str, pos: Pos) -> R<TE> {
        if let ExprKind::Var(n) = &base.kind {
            if let Some(l) = self.lookup(n) {
                if l.state {
                    let f = self.state_field(name, pos)?;
                    return Ok(TE { e: TExpr::GlobalGet(f.slot), ty: f.ty });
                }
                if l.mail == START_VALUES {
                    let Owner::Actor { a } = self.owner else { unreachable!("starting values exist only in an actor") };
                    let actor = &self.g.actors[a as usize];
                    let index = actor.values.iter().position(|v| v == name).ok_or_else(|| Diagnostic::new(
                        pos, "E_INIT_UNKNOWN", format!("init of actor '{}' declares no '{name}'", actor.name)))?;
                    return Ok(TE { e: TExpr::Local(index as u32), ty: Type::Int });
                }
                if let Some(payload) = l.mail {
                    return match name {
                        "value" if payload == Type::Bool => Ok(TE {
                            e: TExpr::Bin(
                                BinOp::Ne,
                                Box::new(TE {
                                    e: TExpr::Local(0),
                                    ty: Type::Int,
                                }),
                                Box::new(TE {
                                    e: TExpr::I64(0),
                                    ty: Type::Int,
                                }),
                            ),
                            ty: Type::Bool,
                        }),
                        "value" => Ok(TE {
                            e: TExpr::Local(0),
                            ty: Type::Int,
                        }),
                        "sequence" => Ok(TE {
                            e: TExpr::Local(1),
                            ty: Type::Int,
                        }),
                        "recipient" | "sender" => Err(Diagnostic::new(
                            pos,
                            "E_UNSUPPORTED_TYPE",
                            format!("ActorMail.{name} (ActorId values) is not supported by the browser compiler yet"),
                        )),
                        _ => Err(Diagnostic::new(pos, "E_UNBOUND", format!("ActorMail has no member '{name}'"))),
                    };
                }
            } else if self.g.enum_(n).is_some() {
                if let Some(me) = self.actor_name() {
                    return Err(isolation(base.pos, me, "sibling enum", n));
                }
                return self.enum_value(n, name, base.pos, pos);
            } else if self.g.class(n).is_some() {
                return Err(Diagnostic::new(
                    pos,
                    "E_UNSUPPORTED",
                    "static fields are not supported by the browser compiler yet",
                ));
            }
        }
        if let ExprKind::SelfRef = base.kind {
            match self.owner {
                Owner::Class { c, is_static: false, .. } => {
                    return self.field_get(
                        TE {
                            e: TExpr::Local(0),
                            ty: Type::Class(c),
                        },
                        name,
                        pos,
                    )
                }
                Owner::Actor { .. } => return Err(direct_state(name, pos)),
                _ => return Err(Diagnostic::new(base.pos, "E_UNBOUND", "unknown name 'self'")),
            }
        }
        let obj = self.value(base)?;
        self.member_on(obj, name, pos)
    }

    #[inline(never)]
    fn member_on(&mut self, obj: TE, name: &str, pos: Pos) -> R<TE> {
        if obj.ty == Type::Str {
            return Err(string_member_err(name, pos));
        }
        match obj.ty {
            Type::Class(_) => self.field_get(obj, name, pos),
            Type::ActorRef(_) => Err(Diagnostic::new(
                pos,
                "E_PRIVATE",
                "actor fields are private mailbox-owned state; communicate with send(...)",
            )),
            Type::SendAck if name == "sequence" => Ok(TE { ty: Type::Int, ..obj }),
            Type::SendError if name == "code" => Ok(TE {
                e: TExpr::Bin(BinOp::Sub, Box::new(TE { e: TExpr::I64(0), ty: Type::Int }), Box::new(TE { ty: Type::Int, ..obj })),
                ty: Type::Int,
            }),
            Type::SendError if name == "message" => self.send_error_message(obj, pos),
            Type::SendResult if matches!(name, "is_ok" | "is_err") =>
                Err(type_err(pos, format!("'{name}' is a method; call it with ()"))),
            t => Err(type_err(pos, format!("{} has no member '{name}'", self.tn(t)))),
        }
    }

    /// The text for the code of a `SendError`, which is read once.
    fn send_error_message(&mut self, error: TE, pos: Pos) -> R<TE> {
        let tmp = self.temp(Type::Int, pos)?;
        let mut text = None;
        for (code, words) in SEND_ERRORS {
            let (offset, len) = self.string(words, pos)?;
            let words = TE { e: TExpr::StrConst(offset, len), ty: Type::Str };
            text = Some(match text {
                None => words,
                Some(others) => {
                    let code = TE { e: TExpr::I64(-code), ty: Type::Int };
                    let read = TE { e: TExpr::Local(tmp), ty: Type::Int };
                    let is = TE { e: TExpr::Bin(BinOp::Eq, Box::new(read), Box::new(code)), ty: Type::Bool };
                    TE { e: TExpr::Ternary(Box::new(is), Box::new(words), Box::new(others)), ty: Type::Str }
                }
            });
        }
        Ok(TE {
            e: TExpr::InlineTask { body: vec![TStmt::Set(tmp, TE { ty: Type::Int, ..error })], value: text.map(Box::new) },
            ty: Type::Str,
        })
    }

    fn field_get(&mut self, obj: TE, name: &str, pos: Pos) -> R<TE> {
        let Type::Class(c) = obj.ty else {
            unreachable!("field_get on a class")
        };
        let class = &self.g.classes[c as usize];
        let f = match class.fields.iter().find(|f| f.name == name) {
            Some(f) => f,
            None => {
                let what = if class.methods.iter().any(|m| m.name == name) {
                    format!("'{}.{name}' is a method; call it with ()", class.name)
                } else {
                    format!("class '{}' has no field '{name}'", class.name)
                };
                return Err(Diagnostic::new(pos, "E_UNBOUND", what));
            }
        };
        if !f.public && self.inside_class() != Some(c) {
            return Err(Diagnostic::new(
                pos,
                "E_PRIVATE",
                format!(
                    "private field '{}.{name}' is accessible only from code declared in class {}",
                    class.name, class.name
                ),
            ));
        }
        Ok(TE {
            e: TExpr::FieldGet {
                obj: Box::new(obj),
                offset: f.slot,
            },
            ty: f.ty,
        })
    }

    fn method_call(&mut self, base: &Expr, name: &str, args: &[Expr], pos: Pos) -> R<TE> {
        // Class.static(args)
        if let ExprKind::Var(n) = &base.kind {
            if self.lookup(n).is_none() {
                if let Some(c) = self.g.class(n) {
                    if let Some(me) = self.actor_name() {
                        return Err(isolation(base.pos, me, "sibling class", n));
                    }
                    let class = &self.g.classes[c as usize];
                    let m = match class.methods.iter().find(|m| m.name == name) {
                        Some(m) => m.clone(),
                        None => {
                            return Err(Diagnostic::new(
                                pos,
                                "E_UNBOUND",
                                format!("class '{n}' has no static function '{name}'"),
                            ))
                        }
                    };
                    if !m.is_static {
                        return Err(type_err(pos, format!("'{n}.{name}' is an instance method; call it on an instance")));
                    }
                    if !m.public && self.inside_class() != Some(c) {
                        return Err(Diagnostic::new(
                            pos,
                            "E_PRIVATE",
                            format!("private static function '{n}.{name}' is accessible only from code declared in class {n}"),
                        ));
                    }
                    let label = format!("{n}.{name}");
                    self.arity(&label, m.params.len(), args.len(), pos)?;
                    let targs = self.args(&label, args, &m.params)?;
                    return Ok(TE {
                        e: TExpr::Call(m.idx, targs),
                        ty: m.ret,
                    });
                }
                if self.g.enum_(n).is_some() || self.g.actor(n).is_some() {
                    return Err(Diagnostic::new(pos, "E_UNSUPPORTED", format!("'{n}' has no callable members")));
                }
            }
        }
        // self.method(args)
        if let ExprKind::SelfRef = base.kind {
            match self.owner {
                Owner::Class { c, is_static: false, .. } => {
                    let recv = TE {
                        e: TExpr::Local(0),
                        ty: Type::Class(c),
                    };
                    return self.instance_call(recv, c, name, args, pos);
                }
                Owner::Actor { a } => {
                    let actor = &self.g.actors[a as usize];
                    if name == "take_init" {
                        return Err(Diagnostic::new(pos, "E_INIT_TAKE",
                            "only the first statement of on_start can take the starting values: const data = self.take_init();"));
                    }
                    if name == "on_start" {
                        return Err(Diagnostic::new(pos, "E_ACTOR",
                            "on_start runs only when the actor starts; it cannot be called"));
                    }
                    if name == "receive" {
                        return Err(Diagnostic::new(
                            pos,
                            "E_ACTOR",
                            "receive runs only for delivered mail; it cannot be called directly",
                        ));
                    }
                    let m = match actor.methods.iter().find(|m| m.name == name) {
                        Some(m) => m.clone(),
                        None => {
                            return Err(Diagnostic::new(
                                pos,
                                "E_UNBOUND",
                                format!("actor '{}' has no method '{name}'", actor.name),
                            ))
                        }
                    };
                    let label = format!("{}.{name}", actor.name);
                    self.arity(&label, m.params.len(), args.len(), pos)?;
                    let targs = self.args(&label, args, &m.params)?;
                    return Ok(TE {
                        e: TExpr::Call(m.idx, targs),
                        ty: m.ret,
                    });
                }
                _ => return Err(Diagnostic::new(base.pos, "E_UNBOUND", "unknown name 'self'")),
            }
        }
        // Explicit mutable setters use the same checked projection gate as
        // exclusive call arguments. Only a named root or immediate child
        // is admitted; all other receiver paths must fail closed below.
        let mutable_target = match &base.kind {
            ExprKind::Var(n) => self.lookup(n).and_then(|l| match l.ty {
                Type::Class(c) => Some(c), _ => None,
            }),
            ExprKind::Member(parent, field) => {
                if let ExprKind::Var(n) = &parent.kind {
                    self.lookup(n).and_then(|l| match l.ty {
                        Type::Class(c) => self.g.classes[c as usize].fields.iter()
                            .find(|f| &f.name == field).and_then(|f| match f.ty {
                                Type::Class(child) => Some(child), _ => None,
                            }),
                        _ => None,
                    })
                } else { None }
            }
            _ => None,
        };
        if let Some(c) = mutable_target {
            if let Some(m) = self.g.classes[c as usize].methods.iter()
                .find(|m| m.name == name && m.mutable_receiver).cloned() {
                if !m.public && self.inside_class() != Some(c) {
                    return Err(Diagnostic::new(pos, "E_PRIVATE", "private mutable method"));
                }
                self.arity(name, m.params.len(), args.len(), pos)?;
                if args.iter().any(|a| !matches!(&a.kind,
                    ExprKind::Int(_) | ExprKind::Bool(_) | ExprKind::Float(_) | ExprKind::Str(_) | ExprKind::Var(_))) {
                    return Err(Diagnostic::new(pos, "E_COPY_UNPROVEN",
                        "mutable setter arguments must be effect-free scalar literals or bindings"));
                }
                let projected = Expr {
                    kind: ExprKind::Call("$mut_arg".to_string(), vec![base.clone()]),
                    pos,
                };
                let receiver = self.exclusive_nested_arg(&projected, Type::Class(c))?;
                let mut targs = vec![receiver];
                targs.extend(self.args(name, args, &m.params)?);
                return Ok(TE { e: TExpr::Call(m.idx, targs), ty: m.ret });
            }
        }
        let recv = self.value(base)?;
        self.method_on(recv, name, args, pos)
    }

    #[inline(never)]
    fn method_on(&mut self, recv: TE, name: &str, args: &[Expr], pos: Pos) -> R<TE> {
        if recv.ty == Type::Str {
            return self.string_method(recv, name, args, pos);
        }
        match recv.ty {
            Type::Class(c) => self.instance_call(recv, c, name, args, pos),
            Type::ActorRef(a) => {
                let actor = &self.g.actors[a as usize];
                if name != "send" {
                    return Err(Diagnostic::new(
                        pos,
                        "E_UNSUPPORTED",
                        format!(
                            "calling actor methods directly ('{}.{name}') is not supported; send a message with send(...)",
                            actor.name
                        ),
                    ));
                }
                if actor.receive_idx.is_none() {
                    return Err(type_err(
                        pos,
                        format!(
                            "actor '{}' has no receive(ActorMail<T>) handler, so it cannot accept send",
                            actor.name
                        ),
                    ));
                }
                let (payload, actor_name) = (actor.payload, actor.name.clone());
                self.arity("ActorRef.send", 1, args.len(), pos)?;
                let v = self.value(&args[0])?;
                if v.ty != payload {
                    return Err(type_err(
                        args[0].pos,
                        format!(
                            "ActorRef.send mailbox value has type {} but '{actor_name}' receives ActorMail<{}>",
                            self.tn(v.ty),
                            self.tn(payload)
                        ),
                    ));
                }
                self.imports.push(Import::ActorSendResult);
                Ok(TE {
                    e: TExpr::Send {
                        target: Box::new(recv),
                        value: Box::new(v),
                        answer: true,
                    },
                    ty: Type::SendResult,
                })
            }
            Type::SendResult if matches!(name, "is_ok" | "is_err") => {
                self.arity(name, 0, args.len(), pos)?;
                Ok(send_accepted(recv, name == "is_ok"))
            }
            t => Err(type_err(pos, format!("{} has no method '{name}'", self.tn(t)))),
        }
    }

    fn instance_call(&mut self, recv: TE, c: u32, name: &str, args: &[Expr], pos: Pos) -> R<TE> {
        let class = &self.g.classes[c as usize];
        let m = match class.methods.iter().find(|m| m.name == name) {
            Some(m) => m.clone(),
            None => {
                return Err(Diagnostic::new(
                    pos,
                    "E_UNBOUND",
                    format!("class '{}' has no method '{name}'", class.name),
                ))
            }
        };
        let cname = class.name.clone();
        if m.mutable_receiver {
            return Err(Diagnostic::new(pos, "E_COPY_READONLY",
                "mutable method requires a proven exclusive named receiver"));
        }
        if m.is_static {
            return Err(type_err(
                pos,
                format!("'{cname}.{name}' is a static function; call it as {cname}.{name}(...)"),
            ));
        }
        if !m.public && self.inside_class() != Some(c) {
            return Err(Diagnostic::new(
                pos,
                "E_PRIVATE",
                format!("private method '{cname}.{name}' is accessible only from code declared in class {cname}"),
            ));
        }
        let label = format!("{cname}.{name}");
        self.arity(&label, m.params.len(), args.len(), pos)?;
        let mut targs = vec![recv];
        targs.extend(self.args(&label, args, &m.params)?);
        Ok(TE {
            e: TExpr::Call(m.idx, targs),
            ty: m.ret,
        })
    }

    fn copy_value(&mut self, name: &str, args: &[Expr], pos: Pos, binding: bool) -> R<TE> {
        if args.len() != 1 || matches!(self.owner, Owner::FieldInit { .. }) {
            return Err(Diagnostic::new(pos, "E_COPY_UNPROVEN", "invalid copy operand context"));
        }
        let value = self.value(&args[0])?;
        match value.ty {
            Type::Int | Type::Bool | Type::Float | Type::Str | Type::Enum(_) => Ok(value),
            Type::Class(ci) if binding && self.owner == Owner::TopLevel
                && matches!(&args[0].kind, ExprKind::Var(_))
                && matches!(&value.e, TExpr::Local(_)) => {
                if self.has_mutable_nested(value.ty) {
                    let TExpr::Local(slot) = &value.e else { unreachable!() };
                    if !self.nested_linear || !self.fresh_copy_roots.contains(slot) || self.moved.contains(slot) {
                        return Err(Diagnostic::new(pos, "E_COPY_UNPROVEN", "mutable nested copy requires a proven direct lexical root"));
                    }
                }
                let info = &self.g.classes[ci as usize];
                let idx = if name == "$copy_deep" { info.deep_idx } else { info.shallow_idx };
                let idx = idx.ok_or_else(|| Diagnostic::new(pos, "E_COPY_OVERRIDE",
                    "custom copy method is not a verified copy capability"))?;
                let ty = value.ty;
                Ok(TE { e: TExpr::Call(idx, vec![value]), ty })
            }
            _ => Err(Diagnostic::new(pos, "E_COPY_UNPROVEN",
                "copy requires an intrinsic scalar or a named flat class in a local binding")),
        }
    }

    /// Read only syntactically stable argument types before selecting a
    /// target. No speculative consumption, effect execution or AST rewriting.
    /// More complex expressions need an explicitly typed local in this slice.
    fn overload_item(&self, arg: &Expr) -> R<crate::call_presence_v2::Item> {
        use crate::call_presence_v2::Item;
        let ty = match &arg.kind {
            ExprKind::Int(_) => Type::Int,
            ExprKind::Bool(_) => Type::Bool,
            ExprKind::Float(_) => Type::Float,
            ExprKind::Str(_) => Type::Str,
            ExprKind::Var(name) if name == "None" => return Ok(Item::UntypedNone),
            ExprKind::Var(name) => self.lookup(name)
                .filter(|l| l.mail.is_none() && !l.state)
                .map(|l| l.ty)
                .ok_or_else(|| Diagnostic::new(arg.pos, "E_UNBOUND",
                    format!("unknown or unsupported overload argument '{name}'")))?,
            ExprKind::Call(name, args) if name == "Some" && args.len() == 1 => {
                match self.overload_item(&args[0])? {
                    Item::Typed(Type::Int) => Type::OptionInt,
                    Item::Typed(Type::ResultIntStr) => Type::OptionResultIntStr,
                    _ => return Err(type_err(arg.pos, "unsupported Some payload for typed overload")),
                }
            }
            _ => return Err(Diagnostic::new(arg.pos, "E_UNSUPPORTED",
                "typed overload argument needs a literal, typed binding, or supported Some payload")),
        };
        Ok(Item::Typed(ty))
    }

    fn call(&mut self, name: &str, args: &[Expr], pos: Pos) -> R<TE> {
        if name == "$mut_arg" { return Err(Diagnostic::new(pos, "E_BORROW", "borrow! argument requires a verified exclusive formal")); }
        if matches!(name, "$copy_shallow" | "$copy_deep") {
            return self.copy_value(name, args, pos, false);
        }
        if name == "\0is_omitted" {
            if self.owner != Owner::TopLevel || args.len() != 1 {
                return Err(Diagnostic::new(pos, "E_OMISSION_PROVENANCE", "is omitted requires an omittable formal"));
            }
            if let ExprKind::Var(n) = &args[0].kind {
                if let Some(local) = self.lookup(n) {
                    let hidden = format!("\0omitted:{}", local.slot);
                    if let Some(bit) = self.lookup(&hidden) {
                        return Ok(TE { e: TExpr::Local(bit.slot), ty: Type::Bool });
                    }
                }
            }
            return Err(Diagnostic::new(pos, "E_OMISSION_PROVENANCE", "is omitted requires an original omittable formal binding"));
        }
        if matches!(self.owner, Owner::FieldInit { .. }) {
            return Err(Diagnostic::new(pos, "E_UNSUPPORTED", "calls in a field initializer"));
        }
        if matches!(name, "And" | "Or" | "Xor") {
            if self.lookup(name).is_none() {
                if args.len() != 2 {
                    return Err(Diagnostic::new(
                        pos,
                        "E_ARITY",
                        format!("{name} takes 2 arguments, found {}", args.len()),
                    ));
                }
                let a = self.value(&args[0])?;
                // `And(a, b)` is `a ? b : false` and `Or(a, b)` is
                // `a ? true : b`, exactly like `&&` and `||`. The second
                // operand is still fully checked when it can never run.
                let c = self.ternary_arm(&args[1], match name {
                    "And" => matches!(&a.e, TExpr::Bool(false)),
                    "Or" => matches!(&a.e, TExpr::Bool(true)),
                    _ => false,
                })?;
                if a.ty != Type::Bool || c.ty != Type::Bool {
                    return Err(type_err(pos, format!("{name} needs bool arguments")));
                }
                let (a, c) = (Box::new(a), Box::new(c));
                let constant = |b| Box::new(TE { e: TExpr::Bool(b), ty: Type::Bool });
                return Ok(TE {
                    e: match name {
                        "And" => TExpr::Ternary(a, c, constant(false)),
                        "Or" => TExpr::Ternary(a, constant(true), c),
                        _ => TExpr::Xor(a, c),
                    },
                    ty: Type::Bool,
                });
            }
        }
        if name == "stdio.print" || name == "stdio.println" {
            let newline = name == "stdio.println";
            if args.len() != 1 {
                return Err(Diagnostic::new(
                    pos,
                    "E_ARITY",
                    format!("{name} takes 1 argument, found {}", args.len()),
                ));
            }
            if newline {
                self.imports.push(Import::PrintNewline);
            }
            if let ExprKind::Str(s) = &args[0].kind {
                let (offset, len) = self.string(s, pos)?;
                self.imports.push(Import::PrintStr);
                return Ok(TE {
                    e: TExpr::PrintStr { offset, len, newline },
                    ty: Type::Void,
                });
            }
            let v = self.value(&args[0])?;
            return match v.ty {
                Type::Float => {
                    self.imports.push(Import::PrintF64);
                    Ok(TE {
                        e: TExpr::Print {
                            value: Box::new(v),
                            newline,
                        },
                        ty: Type::Void,
                    })
                }
                Type::Str => {
                    self.imports.push(Import::PrintStr);
                    let tmp = self.temp(Type::Str, pos)?;
                    Ok(TE {
                        e: TExpr::PrintStrVal {
                            value: Box::new(v),
                            tmp,
                            newline,
                        },
                        ty: Type::Void,
                    })
                }
                Type::Int | Type::Bool => {
                    self.imports
                        .push(if v.ty == Type::Int { Import::PrintI64 } else { Import::PrintBool });
                    Ok(TE {
                        e: TExpr::Print {
                            value: Box::new(v),
                            newline,
                        },
                        ty: Type::Void,
                    })
                }
                Type::Class(c) => self.print_object(v, c, newline, pos),
                t => Err(Diagnostic::new(
                    args[0].pos,
                    "E_UNSUPPORTED",
                    format!("printing a {} value is not supported by the browser compiler yet", self.tn(t)),
                )),
            };
        }
        if self.lookup(name).is_some() {
            return Err(Diagnostic::new(
                pos,
                "E_UNSUPPORTED",
                format!("'{name}' is a local value, not a function"),
            ));
        }
        if let Some(me) = self.actor_name() {
            if self.g.names.contains_key(name) {
                return Err(isolation(pos, me, "file/module callable", name));
            }
        }
        if let Some(family) = self.g.presence_families.get(name) {
            use crate::call_presence_v2::{self, Item, Origin, Error};
            let items = args.iter().map(|a| {
                if matches!(&a.kind, ExprKind::Var(n) if (n == "omit" || n == "_") && self.lookup(n).is_none()) {
                    Ok(Item::Hole)
                } else {
                    self.overload_item(a)
                }
            }).collect::<R<Vec<_>>>()?;
            let candidates = family.iter().map(|s| s.1.clone()).collect::<Vec<_>>();
            let plan = call_presence_v2::select(&candidates, &items).map_err(|err| {
                Diagnostic::new(pos, match err {
                    Error::Ambiguous => "E_AMBIGUOUS",
                    Error::NoMatch => "E_ARITY",
                    _ => "E_DUPLICATE",
                }, format!("omittable overload selection for '{name}' failed: {err:?}"))
            })?;
            let (idx, formals, ret) = family[plan.candidate].clone();
            if self.g.exclusive_mutators.contains(&idx) { return Err(Diagnostic::new(pos, "E_COPY_UNPROVEN", "exclusive authority requires direct call lowering")); }
            let mut typed = Vec::new();
            let mut provenance = Vec::new();
            for (formal, slot) in formals.iter().zip(&plan.slots) {
                let supplied = match slot.origin {
                    Origin::Supplied(i) => {
                        let value = self.consume_expected(&args[i], formal.ty)?;
                        if value.ty != formal.ty { return Err(type_err(pos, "selected argument type differs")); }
                        typed.push(value);
                        true
                    }
                    Origin::ExplicitHole(_) | Origin::Absent => {
                        let none = Expr { kind: ExprKind::Var("None".into()), pos };
                        typed.push(self.consume_expected(&none, formal.ty)?);
                        false
                    }
                };
                if formal.omittable {
                    provenance.push(TE { e: TExpr::Bool(!supplied), ty: Type::Bool });
                }
            }
            typed.extend(provenance);
            return Ok(TE { e: TExpr::Call(idx, typed), ty: ret });
        }
        let key = (name.to_string(), args.len());
        if let Some(family) = self.g.overloads.get(&key) {
            use crate::call_presence_v2::{self, Formal, Error};
            let items = args.iter().map(|a| self.overload_item(a)).collect::<R<Vec<_>>>()?;
            let candidates = family.iter().map(|s| s.1.iter().map(|&ty| Formal {
                ty, omittable: false, none_default: false, omission_default: false,
            }).collect::<Vec<_>>()).collect::<Vec<_>>();
            let plan = call_presence_v2::select(&candidates, &items).map_err(|err| {
                Diagnostic::new(pos, match err {
                    Error::Ambiguous => "E_AMBIGUOUS",
                    Error::NoMatch => "E_TYPE",
                    _ => "E_DUPLICATE",
                }, format!("typed overload selection for '{name}' failed: {err:?}"))
            })?;
            let (idx, params, ret) = family[plan.candidate].clone();
            if self.g.exclusive_mutators.contains(&idx) { return Err(Diagnostic::new(pos, "E_COPY_UNPROVEN", "exclusive authority requires direct call lowering")); }
            // The ordinary ownership/type checker still verifies every operand
            // against the selected signature, in source order, exactly once.
            let targs = self.args(name, args, &params)?;
            return Ok(TE { e: TExpr::Call(idx, targs), ty: ret });
        }
        let (idx, params, ret) = match self.g.sigs.get(&key) {
            Some(s) => s.clone(),
            None => {
                return Err(match self.g.names.get(name) {
                    Some(arities) => Diagnostic::new(
                        pos,
                        "E_ARITY",
                        format!(
                            "call arity mismatch: '{name}' takes {} argument(s), found {}",
                            arities.iter().map(|a| a.to_string()).collect::<Vec<_>>().join(" or "),
                            args.len()
                        ),
                    ),
                    None if self.g.class(name).is_some() => Diagnostic::new(
                        pos,
                        "E_NEW_REQUIRED",
                        format!("'{name}' is a class; create instances with new {name}(...)"),
                    ),
                    None => Diagnostic::new(pos, "E_UNBOUND", format!("unknown name '{name}'")),
                })
            }
        };
        let targs = if self.g.exclusive_mutators.contains(&idx) {
            vec![self.exclusive_nested_arg(&args[0], params[0])?]
        } else { self.args(name, args, &params)? };
        Ok(TE {
            e: TExpr::Call(idx, targs),
            ty: ret,
        })
    }

    /// The Java reference's string members (TypeChecker string member
    /// table) that lower without allocation.
    fn string_method(&mut self, recv: TE, name: &str, args: &[Expr], pos: Pos) -> R<TE> {
        let (op, arity) = match name {
            "trim" => (StrOp::Trim, 0),
            "starts_with" => (StrOp::StartsWith, 1),
            "ends_with" => (StrOp::EndsWith, 1),
            "contains_literal" => (StrOp::Contains, 1),
            _ => return Err(string_member_err(name, pos)),
        };
        let label = format!("string.{name}");
        self.arity(&label, arity, args.len(), pos)?;
        let arg = match args.first() {
            Some(a) => {
                let v = self.value(a)?;
                if v.ty != Type::Str {
                    return Err(type_err(a.pos, format!("{label} needs a string argument, found {}", self.tn(v.ty))));
                }
                Some(Box::new(v))
            }
            None => None,
        };
        Ok(TE {
            ty: if op == StrOp::Trim { Type::Str } else { Type::Bool },
            e: TExpr::Str(op, Box::new(recv), arg),
        })
    }

    fn string(&mut self, s: &str, pos: Pos) -> R<(u32, u32)> {
        if self.data.len() + s.len() > MAX_STRING_DATA {
            return Err(Diagnostic::new(pos, "E_SOURCE_LIMIT", "too much string literal data"));
        }
        let offset = self.data.len() as u32;
        self.data.extend_from_slice(s.as_bytes());
        Ok((offset, s.len() as u32))
    }

    /// `Name{a=1, b=true}`: the Java reference's object rendering.
    fn print_object(&mut self, v: TE, c: u32, newline: bool, pos: Pos) -> R<TE> {
        let class = &self.g.classes[c as usize];
        let mut text = format!("{}{{", class.name);
        let mut plan: Vec<(String, Option<(u32, Type)>)> = Vec::new();
        for (i, f) in class.fields.iter().enumerate() {
            if matches!(f.ty, Type::Class(_)) {
                return Err(Diagnostic::new(pos, "E_UNSUPPORTED", "printing nested object fields is not supported"));
            }
            if let Type::Enum(_) = f.ty {
                return Err(Diagnostic::new(
                    pos,
                    "E_UNSUPPORTED",
                    format!("printing class '{}' with enum field '{}' is not supported yet", class.name, f.name),
                ));
            }
            if i > 0 {
                text.push_str(", ");
            }
            text.push_str(&f.name);
            text.push('=');
            plan.push((std::mem::take(&mut text), Some((f.slot, f.ty))));
        }
        text.push('}');
        plan.push((text, None));
        let mut pieces = Vec::new();
        for (s, field) in plan {
            let (off, len) = self.string(&s, pos)?;
            pieces.push(PrintPiece::Str(off, len));
            if let Some((offset, ty)) = field {
                self.imports.push(match ty {
                    Type::Int => Import::PrintI64,
                    Type::Float => Import::PrintF64,
                    Type::Str => Import::PrintStr,
                    _ => Import::PrintBool,
                });
                pieces.push(PrintPiece::Field(offset, ty));
            }
        }
        self.imports.push(Import::PrintStr);
        let tmp = self.temp(Type::Class(c), pos)?;
        Ok(TE {
            e: TExpr::PrintObj {
                obj: Box::new(v),
                tmp,
                pieces,
                newline,
            },
            ty: Type::Void,
        })
    }
}


/// Check proposed nominal actor interfaces *inside the production AST*.
/// This does not typecheck the concrete method bodies or enable codegen.
/// It prevents duplicate or incompatible in-actor/out-of-line declarations.
pub fn check_target_actor_interface(program: &Program) -> R<()> {
    let Some(interface) = &program.actor_interface else { return Ok(()); };
    for (i, name) in interface.forwards.iter().enumerate() {
        if interface.forwards[..i].contains(name) {
            return Err(Diagnostic::new(Pos::default(), "E_DUPLICATE",
                format!("duplicate forward actor '{name}'")));
        }
    }
    for (i, actor) in program.actors.iter().enumerate() {
        if !interface.forwards.contains(&actor.name) {
            return Err(Diagnostic::new(actor.pos, "E_UNBOUND",
                format!("actor definition '{}' has no matching declaration", actor.name)));
        }
        if program.actors[..i].iter().any(|a| a.name == actor.name) {
            return Err(Diagnostic::new(actor.pos, "E_DUPLICATE",
                format!("duplicate concrete actor '{}'", actor.name)));
        }
        let owner = interface.forwards.iter().position(|n| n == &actor.name)
            .expect("validated actor declaration");
        for method in interface.methods.iter().filter(|m| m.owner as usize == owner) {
            if method.name == "receive" {
                return Err(Diagnostic::new(method.pos, "E_SIGNATURE",
                    "receive is a sealed actor lifecycle handler"));
            }
            if actor.fields.iter().any(|f| f.name == method.name) {
                return Err(Diagnostic::new(method.pos, "E_DUPLICATE",
                    format!("receiver '{}.{}' collides with actor state", actor.name, method.name)));
            }
            for inside in &actor.methods {
                if inside.name == method.name && inside.params.len() == method.params.len() {
                    let equal = inside.ret == method.ret &&
                        inside.public == method.public &&
                        inside.params.iter().zip(&method.params).all(|(a,b)| a.ty == b.ty);
                    return Err(Diagnostic::new(method.pos,
                        if equal { "E_DUPLICATE" } else { "E_SIGNATURE" },
                        format!("receiver '{}.{}' collides with in-actor method",
                            actor.name, method.name)));
                }
            }
        }
    }
    Ok(())
}

/// Whether `value` names an existing place whose type is neither copied as a
/// scalar nor tracked by the class move checker. `<-` retires such a source,
/// which this compiler cannot prove, so the caller must reject it.
/// A string is a value, like a number: both names keep it.
fn transfers_place(value: &Expr, ty: Type) -> bool {
    if matches!(ty, Type::Int | Type::Bool | Type::Str | Type::Float | Type::Enum(_) | Type::ActorRef(_) | Type::Class(_)) {
        return false;
    }
    match &value.kind {
        // `None` is a constructor, not a binding.
        ExprKind::Var(name) => name != "None",
        ExprKind::Member(..) => true,
        ExprKind::Ternary(_, yes, no) => transfers_place(yes, ty) || transfers_place(no, ty),
        _ => false,
    }
}
