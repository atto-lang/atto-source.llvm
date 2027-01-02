//! Untyped syntax tree produced by the parser.

use crate::diag::Pos;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Type {
    Int,
    Bool,
    Void,
    /// `float` / `f64`: IEEE-754 binary64 (Java `double`).
    Float,
    /// `string` / `String`: immutable UTF-8 text, a view into the module's
    /// string data (no heap).
    Str,
    /// Unresolved user type name: index into [`Program::type_names`].
    /// The checker replaces it with `Class` or `Enum`.
    Named(u32),
    /// Unresolved `ActorRef<Name>`: index into [`Program::type_names`].
    NamedRef(u32),
    /// Instance of `Program::classes[i]` (a heap reference).
    Class(u32),
    /// Value of `Program::enums[i]`.
    Enum(u32),
    /// `ActorRef<A>` for `Program::actors[i]`: a copyable mailbox capability.
    ActorRef(u32),
    /// First executable ADT profiles; their payloads use the checked module heap.
    /// Other generic instantiations reject without emitting an artifact.
    OptionInt,
    ResultIntStr,
    /// First nested ADT profile: Some(Result<int,string>) or None.
    /// Generic ADT instantiations remain deliberately restricted.
    OptionResultIntStr,
    /// `Result<Ack,SendError>`: what `send` returns. An `int` in every backend:
    /// the message's sequence number if it was accepted, else minus the error code.
    SendResult,
    /// The payload of its `Ok`, with the same value.
    SendAck,
    /// The payload of its `Err`, with the same value.
    SendError,
    /// Bounded, owned guest-Wasm generator handle for the admitted subset.
    GeneratorInt,
}

/// The name under which the parser records this type, for the checker to resolve.
pub const SEND_RESULT: &str = "Result<Ack,SendError>";

impl Type {
    /// Name of a scalar type. User types are named by the checker, which
    /// knows the declaration tables.
    pub fn name(self) -> &'static str {
        match self {
            Type::Int => "int",
            Type::Bool => "bool",
            Type::Void => "void",
            Type::Float => "float",
            Type::Str => "string",
            Type::OptionInt => "Option<int>",
            Type::ResultIntStr => "Result<int,string>",
            Type::OptionResultIntStr => "Option<Result<int,string>>",
            Type::SendResult => SEND_RESULT,
            Type::SendAck => "Ack",
            Type::SendError => "SendError",
            Type::GeneratorInt => "Generator<int>",
            _ => "object",
        }
    }
}

#[derive(Clone, Debug, Default)]
pub struct Program {
    pub funcs: Vec<Func>,
    pub classes: Vec<ClassDecl>,
    pub enums: Vec<EnumDecl>,
    pub actors: Vec<ActorDecl>,
    /// Optional non-executable out-of-line actor interface in the production AST.
    /// Executable actor code still uses the normal actors field above.
    pub actor_interface: Option<ActorInterface>,
    /// Spellings referenced by `Type::Named` / `Type::NamedRef`.
    pub type_names: Vec<(String, Pos)>,
}


/// Target-only nominal actor interface retained in the production Program AST.
/// Indices in method ActorRef types refer to forwards, NOT executable actors.
/// The backend must not emit this partial interface.
#[derive(Clone, Debug)]
pub struct ActorInterface {
    pub namespace: Option<String>,
    pub forwards: Vec<String>,
    pub methods: Vec<ActorInterfaceMethod>,
}

/// Typed out-of-line receiver signature; its body is not lowered.
#[derive(Clone, Debug)]
pub struct ActorInterfaceMethod {
    pub owner: u32,
    pub name: String,
    pub params: Vec<Param>,
    pub ret: Type,
    pub mutable: bool,
    pub public: bool,
    pub pos: Pos,
}

/// Who may assign a field after its initializer ran.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum FieldMode {
    /// Integer field with no default. Only the checked constructor may initialize it.
    DeferredFinal,
    /// `name: T = e`, `final ...`, `val`/`const` fields: never reassigned.
    Final,
    /// Class `T name: e`, `mut T name = e`, `let T name = e`: the constructor
    /// may assign it; methods see a read-only `self` (Java ownership rule).
    Constructor,
    /// Actor `let T name = e`: mailbox-owned state, assigned only inside `handle_state(critical-write ...)`.
    ActorState,
    /// Actor `let T name;`: like `ActorState`, but `on_start` gives the first value.
    /// The field's `init` holds the zero that the slot has until then.
    ActorStart,
}

#[derive(Clone, Debug)]
pub struct Field {
    pub name: String,
    pub pos: Pos,
    pub ty: Type,
    pub public: bool,
    pub mode: FieldMode,
    // Reference mutability is independent of slot rebinding.
    pub referent_mutable: bool,
    pub fixed_val: bool,
    pub init: Expr,
}

#[derive(Clone, Debug)]
pub struct Method {
    pub name: String,
    pub pos: Pos,
    pub public: bool,
    pub is_static: bool,
    /// Explicit mutable receiver; requires checked exclusive authority.
    pub mutable_receiver: bool,
    pub params: Vec<Param>,
    pub ret: Type,
    pub body: Vec<Stmt>,
}

#[derive(Clone, Debug)]
pub struct Constructor {
    pub pos: Pos,
    pub params: Vec<Param>,
    pub body: Vec<Stmt>,
}

/// `[pub] define class Name as { member } end` (grammar.ebnf `class_decl`).
#[derive(Clone, Debug)]
pub struct ClassDecl {
    pub name: String,
    pub pos: Pos,
    pub public: bool,
    pub fields: Vec<Field>,
    pub ctor: Option<Constructor>,
    pub methods: Vec<Method>,
}

/// `define enum Name as Variant ... end`: the oreslang-source.llvm v1 design
/// contract spelling (contracts/v1/design/enum_pattern_cases.json). The Java
/// reference parser does not admit it yet.
#[derive(Clone, Debug)]
pub struct EnumDecl {
    pub name: String,
    pub pos: Pos,
    pub variants: Vec<(String, Pos)>,
}

/// `receive(ActorMail<T> mail): void { ... }`.
#[derive(Clone, Debug)]
pub struct Receive {
    pub pos: Pos,
    pub mail: String,
    pub payload: Type,
    pub body: Vec<Stmt>,
}

/// Checked actor outbound application DATA effect.
/// The absence of a clause is distinct from an explicit empty effect.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ActorSendEffect {
    /// `sends never`: no application DATA sends, including via helpers.
    Never,
    /// `sends T`: application DATA may only carry payload T.
    Payload(Type),
}

/// `define actor Name as ... end` or `actor Name ... end` (Java Parser).
/// `init { int a; }` and `on_start(): void { ... }` of an actor.
#[derive(Clone, Debug)]
pub struct Start {
    pub pos: Pos,
    /// Starting values that every spawn must supply, all of type int.
    pub values: Vec<String>,
    /// The name that `const name = self.take_init();` binds. Present when
    /// `values` is not empty.
    pub data: Option<String>,
    /// What follows that statement.
    pub body: Vec<Stmt>,
}

/// One `name = expr;` of `spawn A() with { init { ... } }`.
#[derive(Clone, Debug)]
pub struct StartValue {
    pub name: String,
    pub pos: Pos,
    pub value: Expr,
}

#[derive(Clone, Debug)]
pub struct ActorDecl {
    pub name: String,
    pub pos: Pos,
    /// Explicit inbound DATA message contract; retained for all downstream AST checks.
    pub receives: Option<Type>,
    /// Explicit outbound application-message type upper bound, not a recipient count.
    pub sends: Option<ActorSendEffect>,
    pub fields: Vec<Field>,
    pub receive: Option<Receive>,
    pub start: Option<Start>,
    pub methods: Vec<Method>,
}

#[derive(Clone, Debug)]
pub struct Func {
    pub name: String,
    pub pos: Pos,
    /// Explicit `fnc *gen` modifier; not inferred from `yield`.
    pub is_generator: bool,
    pub params: Vec<Param>,
    pub ret: Type,
    pub body: Vec<Stmt>,
}

#[derive(Clone, Debug)]
pub struct Param {
    /// Independent name-position omission marker, not a type or loan flag.
    pub omittable: bool,
    pub name: String,
    pub ty: Type,
    pub mutable: bool,
    /// Explicit prefix mut requests a nonescaping exclusive call loan.
    pub exclusive: bool,
    pub pos: Pos,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum BindKind {
    /// `val`
    Val,
    /// `const`: initializer must be a compile-time constant
    Const,
    /// `let`
    Let,
}

#[derive(Clone, Debug)]
pub enum Stmt {
    Bind {
        kind: BindKind,
        name: String,
        ty: Option<Type>,
        init: Expr,
        pos: Pos,
    },
    Assign {
        name: String,
        value: Expr,
        /// Written `set name <- value`. The arrow transfers a named source,
        /// so the checker must not lower one as an ordinary alias.
        arrow: bool,
        pos: Pos,
    },
    /// `target.field = value`: `self.field` in a class, `s.field` in an actor's
    /// `critical-write` guard.
    FieldAssign {
        target: Expr,
        field: String,
        value: Expr,
        pos: Pos,
    },
    Expr(Expr),
    /// Ordinary guest failure. The checker admits only throw Error(string).
    /// Wasm's fatal traps, panics and host exceptions are never this signal.
    Throw(Expr, Pos),
    Yield(Expr, Pos),
    YieldFrom(Expr, Pos),
    Return(Option<Expr>, Pos),
    If {
        arms: Vec<(Expr, Vec<Stmt>)>,
        otherwise: Option<Vec<Stmt>>,
        pos: Pos,
    },
    While {
        cond: Expr,
        body: Vec<Stmt>,
        pos: Pos,
    },
    Loop {
        body: Vec<Stmt>,
        pos: Pos,
    },
    For {
        init: Option<Box<Stmt>>,
        cond: Option<Expr>,
        update: Option<Box<Stmt>>,
        body: Vec<Stmt>,
        pos: Pos,
    },
    /// Pull-driven `for value in generator do ... done` iteration.
    ForIn {
        name: String,
        source: Expr,
        body: Vec<Stmt>,
        pos: Pos,
    },
    Break(Pos),
    Continue(Pos),
    Block(Vec<Stmt>),
    /// `match subject over on P -> { } ... end` (canonical, source-ordered)
    /// or the legacy `match [first] subject P -> { } ... end`.
    Match {
        subject: Expr,
        arms: Vec<MatchArm>,
        pos: Pos,
    },
}

#[derive(Clone, Debug)]
pub enum Pattern {
    /// `_`, or `else` in the legacy form
    Wild,
    Int(i64),
    /// Bounded constant integer membership, not an array-valued pattern.
    InInts(Vec<i64>),
    /// Statically checked scalar type alternatives.
    StaticTypes(Vec<Type>),
    /// Compile-time-only scalar disjunction, erased during checking.
    ConstSet { ints: Vec<i64>, bools: Vec<bool>, types: Vec<Type> },
    Bool(bool),
    /// lower-case name: binds the subject
    Bind(String),
    /// Whole-subject alias for the copied-scalar match profile.
    Alias { inner: Box<Pattern>, name: String, ty: Option<Type>, rebind: bool },
    /// `Enum.Variant` (oreslang-source.llvm v1 enum design spelling)
    Variant(String, String),
    /// Tagged built-in ADT variant, optionally binding the payload.
    Adt(String, Option<String>),
    /// Parser-owned approval arm; never accepted as an authored pattern.
    Approval { binding: String, selectors: Option<(Vec<i64>, Vec<bool>)> },
}

#[derive(Clone, Debug)]
pub struct MatchArm {
    pub pattern: Pattern,
    pub guard: Option<Expr>,
    pub body: Vec<Stmt>,
    pub pos: Pos,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum UnOp {
    Neg,
    Plus,
    Not,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum BinOp {
    Add,
    Sub,
    Mul,
    /// `/`: always a `float`, even on two ints
    Div,
    /// `Integer.div_trunc(a, b)`: whole-number division, truncating toward zero
    DivTrunc,
    Eq,
    Ne,
    Lt,
    Le,
    Gt,
    Ge,
    /// `,` inside an if/while condition: eager, left-to-right AND
    And,
    /// `|` inside an if/while condition: eager, left-to-right OR
    Or,
}

impl BinOp {
    pub fn symbol(self) -> &'static str {
        match self {
            BinOp::Add => "+",
            BinOp::Sub => "-",
            BinOp::Mul => "*",
            BinOp::Div => "/",
            BinOp::DivTrunc => "Integer.div_trunc",
            BinOp::Eq => "eq",
            BinOp::Ne => "neq",
            BinOp::Lt => "<",
            BinOp::Le => "<=",
            BinOp::Gt => ">",
            BinOp::Ge => ">=",
            BinOp::And => ",",
            BinOp::Or => "|",
        }
    }
}

#[derive(Clone, Debug)]
pub enum ExprKind {
    /// Integer literal. `None` is 2^63, only legal as the operand of unary minus.
    Int(Option<u64>),
    /// float literal, as `f64::to_bits`
    Float(u64),
    Bool(bool),
    Str(String),
    Var(String),
    Unary(UnOp, Box<Expr>),
    /// Unary call-site trap: evaluates its operand once and wraps only
    /// an ordinary guest throw into None, preserving all successful values.
    Trap(Box<Expr>),
    Binary(BinOp, Box<Expr>, Box<Expr>),
    Ternary(Box<Expr>, Box<Expr>, Box<Expr>),
    /// Pure, non-suspending inline task in the current LLVM scalar profile.
    /// The return value belongs to this expression, not its containing function.
    /// Unproven suspension, cleanup and ownership profiles fail closed.
    InlineTask {
        declared: Option<Type>,
        prelude: Vec<Stmt>,
        result: Option<Box<Expr>>,
    },
    /// `self.handle_state(critical-read |s| -> s.f)`, or the same with
    /// `critical-write` and a braced body: the only way an actor reaches its
    /// fields. `state` names the loan inside the guard; a final `return v;`
    /// or `^ v;` of a braced body becomes `result`.
    HandleState {
        write: bool,
        state: String,
        body: Vec<Stmt>,
        result: Option<Box<Expr>>,
    },
    /// Postfix `?`: unwrap Ok/Some or propagate Err/None from the caller.
    Propagate(Box<Expr>),
    /// `name(args)` or the qualified builtins `stdio.print` / `stdio.println`.
    Call(String, Vec<Expr>),
    /// `self`
    SelfRef,
    /// `new Class(args)`
    New(String, Vec<Expr>),
    /// `spawn Actor()`
    /// The actor type and its starting values, in source order.
    Spawn(String, Vec<StartValue>),
    /// `base.name`: field read, `Enum.Variant`, or `mail.value`.
    Member(Box<Expr>, String),
    /// `base.name(args)`: method, `Class.static(args)` or `ref.send(v)`.
    MethodCall(Box<Expr>, String, Vec<Expr>),
}

#[derive(Clone, Debug)]
pub struct Expr {
    pub kind: ExprKind,
    pub pos: Pos,
}
