//! Recursive-descent parser for the browser AttoLang subset.
//!
//! The grammar follows `docs/grammar.ebnf` (Oreslang v0.6) in the Java
//! reference compiler and spec chapter 16. Constructs outside the admitted
//! subset are recognised and rejected with `E_UNSUPPORTED` rather than being
//! mis-parsed or silently approximated.

use crate::ast::*;

// Literal defaults keyed by original formal index, before nominal flattening.
pub(crate) mod attached_options;
use attached_options::SlotDefaults;
use crate::diag::{Diagnostic, Pos};
use crate::lexer::{Tok, Token};

// Internal-only construction tag, consumed by attached value lowering.
pub(crate) const STRUCT_MAKE_PREFIX: &str = "\0struct_make:";
pub(crate) const STRUCT_SHAPE_PREFIX: &str = "\0struct_shape:";

pub const MAX_DEPTH: u32 = 128;
pub const MAX_FUNCS: usize = 1024;
pub const MAX_PARAMS: usize = 32;
/// Members (fields, methods, constructor, receive) in one class or actor,
/// and variants in one enum.
pub const MAX_MEMBERS: usize = 256;
/// Bound on the height of any syntax tree the parser builds. Left-associative
/// operator chains (`a + b + ...`) and `elif` arms are parsed iteratively but
/// produce trees that the checker, emitter and `Drop` walk recursively, so
/// each chain link counts against this budget as well as each nested level.
pub const MAX_TREE_HEIGHT: u32 = 256;

/// Words reserved by the reference lexer (spec chapter 16 keyword table).
const RESERVED: &[&str] = &[
    "unsafe",
    "define",
    "def",
    "module",
    "namespace",
    "contract",
    "conforms",
    "class",
    "struct",
    "interface",
    "trait",
    "type",
    "types",
    "typeof",
    "abstract",
    "extends",
    "implements",
    "impl",
    "import",
    "from",
    "as",
    "fnc",
    "routine",
    "async",
    "sync",
    "suspends",
    "generator",
    "yield",
    "nlex",
    "return",
    "self",
    "super",
    "static",
    "pub",
    "private",
    "const",
    "val",
    "let",
    "mut",
    "if",
    "then",
    "else",
    "elif",
    "elseif",
    "fi",
    "do",
    "done",
    "end",
    "while",
    "for",
    "of",
    "loop",
    "block",
    "break",
    "continue",
    "switch",
    "match",
    "matches",
    "over",
    "default",
    "try",
    "catch",
    "finally",
    "throw",
    "raise",
    "panic",
    "recover",
    "trap",
    "defer",
    "actor",
    "isoactor",
    "shared",
    "untrusted",
    "spawn",
    "pipe",
    "rpipe",
    "rt",
    "await",
    "nb",
    "cb",
    "select",
    "readch",
    "writech",
    "eq",
    "neq",
    "is",
    "new",
    "true",
    "false",
    "null",
    "void",
    "obj",
    "arr",
    "cpu",
    "gpu",
    "quantum",
];

/// Statement-leading keywords that name real AttoLang features this compiler
/// does not lower yet. They are rejected, never approximated.
const UNSUPPORTED_STMT: &[&str] = &[
    "switch",
    "try",
    "select",
    "defer",
    "throw",
    "raise",
    "panic",
    "recover",
    "trap",
    "spawn",
    "await",
    "actor",
    "isoactor",
    "define",
    "import",
    "async",
    "sync",
    "yield",
    "guard",
    "nb",
    "cb",
    "readch",
    "writech",
    "rt",
    "class",
    "struct",
    "module",
    "namespace",
    "interface",
    "trait",
    "type",
    "generator",
    "critical",
];

const UNSUPPORTED_TYPES: &[&str] = &[
    "f32",
    "decimal",
    "complex",
    "complex64",
    "complex128",
    "bigint",
    "i8",
    "i16",
    "i32",
    "i64",
    "u8",
    "u16",
    "u32",
    "u64",
    "uint",
    "Symbol",
    "Option",
    "Result",
    "Array",
    "List",
    "Vector",
    "Slice",
    "Tuple",
    "FixedArray",
    "FixedList",
    "Map",
    "Set",
    "char",
    "byte",
];

pub fn is_reserved(name: &str) -> bool {
    RESERVED.contains(&name)
}

#[derive(Clone, Copy)]
enum NamedPatternTemplate {
    Closed(i128, i128),
    Exact, Between, Below, Above, AtMost, AtLeast,
}

enum NamedLiteralMode {
    Collect,
    Bind(std::collections::BTreeMap<String, Vec<String>>),
}

pub struct Parser {
    allow_deferred_final: bool,
    named_literal_mode: Option<NamedLiteralMode>,
    named_literal_calls: usize,
    toks: Vec<Token>,
    i: usize,
    depth: u32,
    /// Height of the tree path being built; see [`MAX_TREE_HEIGHT`].
    height: u32,
    /// Nonzero while parsing an if/while condition head, where `,` and `|` are
    /// boolean AND / OR (spec chapter 16).
    cond: u32,
    /// Spellings of user type references, see `Type::Named`.
    type_names: Vec<(String, Pos)>,
    fixed_array_slots: bool,
    /// Scope of an explicit generator function body.
    in_generator: bool,
    /// Inside an actor body, where `handle_state` is the state intrinsic.
    in_actor: bool,
    /// Name of the state loan while parsing the body of a `handle_state` guard.
    state_loan: Option<String>,
    struct_target: bool,
    scalar_vars: Vec<(String, Type, bool)>,
    scalar_owners: std::collections::BTreeSet<String>,
    struct_value_bindings: Option<Vec<Pos>>,
    pattern_constants: std::collections::BTreeMap<String, (bool, Pattern)>,
    named_pattern_enums: std::collections::BTreeMap<String, std::collections::BTreeMap<String, NamedPatternTemplate>>,
    pattern_array_elements: std::collections::BTreeMap<String, Vec<Pattern>>,
    pattern_name_uses: std::collections::BTreeSet<usize>,
    pattern_type_spellings: std::collections::BTreeMap<String, Pos>,
    pattern_type_aliases: std::collections::BTreeMap<String, Vec<Type>>,
    pattern_alias_uses: std::collections::BTreeSet<usize>,
    warnings: Vec<Diagnostic>,
    named_stage_allowed: bool,
    named_stage_helpers: Vec<Func>,
}

struct TypeFirstField {
    field: Field,
    /// `T name: e` (class field spelling) rather than `T name = e`.
    init_was_colon: bool,
}

/// Parse-only nominal struct target; never lowered as an identity-bearing class.
#[derive(Clone, Debug)]
pub struct StructWithTarget {
    pub name: String,
    pub pos: Pos,
    pub fields: Vec<(String, Type)>,
    pub constructors: Vec<(bool, Constructor)>,
    pub(crate) delegations: Vec<Option<Vec<Expr>>>,
    // Preserve holes so named calls can skip a default before a required formal.
    pub(crate) ctor_defaults: Vec<SlotDefaults>,
    pub(crate) method_defaults: Vec<SlotDefaults>,
    pub methods: Vec<Method>,
    pub mutable_methods: Vec<usize>,
}

/// All candidates already match the explicitly supplied types. Only a fully
/// supplied signature outranks another. Never break ties by declaration order.
pub(crate) fn attached_overload<T>(
    candidates: impl IntoIterator<Item = (T, bool)>, pos: Pos, kind: &str,
) -> R<Option<T>> {
    let mut exact = None;
    let mut omitted = None;
    let mut tied = false;
    for (candidate, complete) in candidates {
        if complete {
            if exact.replace(candidate).is_some() {
                // Duplicates are rejected at declaration time. A supplied
                // None can match distinct fully supplied Option signatures.
                return Err(Diagnostic::new(pos, "E_AMBIGUOUS", format!("ambiguous {kind} overload")));
            }
        } else if omitted.replace(candidate).is_some() {
            tied = true;
        }
    }
    if exact.is_none() && tied {
        return Err(Diagnostic::new(pos, "E_AMBIGUOUS", format!("ambiguous {kind} overload")));
    }
    Ok(exact.or(omitted))
}

// A label is private syntax metadata, never a source-callable function.
const STRUCT_HOLE: &str = "\0attached_hole";
const STRUCT_LABEL: &str = "\0attached_arg:";
pub(crate) fn supplied_value(arg: &Expr) -> &Expr {
    match &arg.kind {
        ExprKind::Call(marker, args) if marker.starts_with(STRUCT_LABEL) => &args[0],
        _ => arg,
    }
}

// Keep this permutation in lexical order, not formal order. Resolve labels
// over the entire family before filtering on argument count or type.
pub(crate) fn supplied_slots<'a>(
    args: &[Expr], family: impl Iterator<Item = &'a [Param]>, pos: Pos,
) -> R<Vec<usize>> {
    if args.iter().all(|a| !matches!(&a.kind, ExprKind::Call(m, _) if m.starts_with(STRUCT_LABEL))) {
        return Ok((0..args.len()).collect());
    }
    let mut labels: Vec<&str> = Vec::new();
    for params in family {
        for (i, p) in params.iter().enumerate() {
            if i == labels.len() { labels.push(&p.name); }
            else if labels[i] != p.name {
                return Err(Diagnostic::new(pos, "E_ARGUMENT_LABEL", "inconsistent labels across overloads"));
            }
        }
    }
    let mut slots = Vec::new();
    let mut named = false;
    for (i, arg) in args.iter().enumerate() {
        let label = match &arg.kind {
            ExprKind::Call(m, _) => m.strip_prefix(STRUCT_LABEL),
            _ => None,
        };
        let slot = if let Some(label) = label {
            named = true;
            labels.iter().position(|&s| s == label).ok_or_else(||
                Diagnostic::new(arg.pos, "E_ARGUMENT_LABEL", "unknown label"))?
        } else {
            if named { return Err(Diagnostic::new(arg.pos, "E_SYNTAX", "positional after named argument")); }
            i
        };
        if slots.contains(&slot) {
            return Err(Diagnostic::new(arg.pos, "E_DUPLICATE", "duplicate argument"));
        }
        slots.push(slot);
    }
    Ok(slots)
}

// Validate labels and duplicates before removing holes. Retain the original
// argument count as a lower bound on candidate width, including trailing holes.
// A local or formal named omit or _ remains an ordinary argument.
pub(crate) fn attached_arguments<'a, 'p>(
    args: &'a [Expr], family: impl Iterator<Item = &'p [Param]>, pos: Pos,
    bound: impl Fn(&str) -> bool,
) -> R<(Vec<usize>, Vec<&'a Expr>)> {
    let slots = supplied_slots(args, family, pos)?;
    let mut supplied = Vec::new();
    let mut values = Vec::new();
    for (slot, arg) in slots.into_iter().zip(args) {
        let value = supplied_value(arg);
        let value = match &value.kind {
            ExprKind::Call(marker, inner) if marker == STRUCT_HOLE => {
                let [var @ Expr { kind: ExprKind::Var(name), .. }] = inner.as_slice() else {
                    return Err(Diagnostic::new(arg.pos, "E_SYNTAX", "invalid omission marker"));
                };
                if !bound(name) {
                    if matches!(&arg.kind, ExprKind::Call(m, _) if m.starts_with(STRUCT_LABEL)) {
                        return Err(Diagnostic::new(arg.pos, "E_ARGUMENT_LABEL", "named omission payload"));
                    }
                    continue;
                }
                var
            }
            _ => value,
        };
        supplied.push(slot);
        values.push(value);
    }
    Ok((supplied, values))
}

pub(crate) fn omitted_slots(slots: &[usize], count: usize, defaults: &SlotDefaults) -> Option<Vec<usize>> {
    if count > MAX_PARAMS || defaults.values.keys().any(|&slot| slot >= count) { return None; }
    let mut supplied = [false; MAX_PARAMS];
    for &slot in slots {
        if slot >= count || supplied[slot] { return None; }
        supplied[slot] = true;
    }
    let mut missing = Vec::new();
    for (slot, present) in supplied[..count].iter().enumerate() {
        if !present {
            defaults.values.get(&slot)?;
            missing.push(slot);
        }
    }
    Some(missing)
}

impl StructWithTarget {
    /// The experimental attached-value guest profile admits only literal or
    /// immutable scalar parameter arguments. No nominal flattening, self reads,
    /// computed expressions or effects are admitted on a delegation edge.
    pub(crate) fn delegation_plan(&self) -> R<Option<(Vec<Option<usize>>, Vec<u8>)>> {
        use crate::constructor_delegation_rank::{certify, validate, MAX_CONSTRUCTORS};
        let invalid = || Diagnostic::new(self.pos, "E_STRUCT_INIT", "invalid or cyclic scalar constructor delegation");
        if self.delegations.len() != self.constructors.len() { return Err(invalid()); }
        if self.delegations.iter().all(Option::is_none) { return Ok(None); }
        if self.constructors.len() > MAX_CONSTRUCTORS {
            return Err(Diagnostic::new(self.pos, "E_SOURCE_LIMIT", "scalar delegation constructor family exceeds rank certificate limit"));
        }
        if self.fields.iter().any(|(_, ty)| !matches!(ty, Type::Int | Type::Bool))
            || self.constructors.iter().any(|(_, c)| c.params.iter().any(|p| p.mutable || !matches!(p.ty, Type::Int | Type::Bool))) {
            return Err(invalid());
        }
        let mut edges = Vec::with_capacity(self.constructors.len());
        for (i, args) in self.delegations.iter().enumerate() {
            let ctor = &self.constructors[i].1;
            let Some(args) = args else {
                let physical = self.ctor_defaults[i].physical(&ctor.params, ctor.pos)?;
                Parser::prove_struct_constructor(&self.fields, &physical, &ctor.body, ctor.pos)?;
                edges.push(None);
                continue;
            };
            if !ctor.body.is_empty() { return Err(invalid()); }
            let (target, _) = self.delegation_edge(i, args)?;
            edges.push(Some(target));
        }
        let ranks = certify(&edges).map_err(|_| invalid())?;
        validate(&edges, &ranks).map_err(|_| invalid())?;
        Ok(Some((edges, ranks)))
    }
}

/// Members collected from a class or actor body.
#[derive(Default)]
struct Members {
    fields: Vec<Field>,
    ctor: Option<Constructor>,
    methods: Vec<Method>,
    receive: Option<Receive>,
    /// `init { ... }` of an actor.
    values: Option<(Pos, Vec<String>)>,
    /// `on_start` of an actor; its `values` are still empty.
    start: Option<Start>,
}

/// Starting values that one actor can declare.
const MAX_START_VALUES: usize = 256;

fn take_init_error(pos: Pos) -> Diagnostic {
    Diagnostic::new(pos, "E_INIT_TAKE",
        "an actor with init { ... } takes its values once, in the first statement of on_start: const data = self.take_init();")
}

type R<T> = Result<T, Diagnostic>;

fn unsupported(pos: Pos, what: &str) -> Diagnostic {
    Diagnostic::new(pos, "E_UNSUPPORTED", format!("{what} is not supported by the browser compiler yet"))
}

fn lazy_guard_predicate(expr: Expr) -> Expr {
    let pos = expr.pos;
    match expr.kind {
        ExprKind::Binary(BinOp::And, left, right) => Expr {
            kind: ExprKind::Ternary(
                Box::new(lazy_guard_predicate(*left)),
                Box::new(lazy_guard_predicate(*right)),
                Box::new(Expr { kind: ExprKind::Bool(false), pos })),
            pos,
        },
        ExprKind::Binary(BinOp::Or, left, right) => Expr {
            kind: ExprKind::Ternary(
                Box::new(lazy_guard_predicate(*left)),
                Box::new(Expr { kind: ExprKind::Bool(true), pos }),
                Box::new(lazy_guard_predicate(*right))),
            pos,
        },
        kind => Expr { kind, pos },
    }
}

/// Conservative guard preflight: no path may escape through an explicit
/// throw, break, or continue before the required function return. The typed
/// checker still validates return types and exceptional effects separately.
fn guard_has_nonreturn_control_exit(stmts: &[Stmt]) -> bool {
    stmts.iter().any(|stmt| match stmt {
        Stmt::Throw(..) | Stmt::Break(..) | Stmt::Continue(..) => true,
        Stmt::Block(body) => guard_has_nonreturn_control_exit(body),
        Stmt::If { arms, otherwise, .. } =>
            arms.iter().any(|(_, body)| guard_has_nonreturn_control_exit(body))
                || otherwise.as_ref().is_some_and(|body| guard_has_nonreturn_control_exit(body)),
        Stmt::Match { arms, .. } =>
            arms.iter().any(|arm| guard_has_nonreturn_control_exit(&arm.body)),
        Stmt::While { body, .. } | Stmt::Loop { body, .. }
        | Stmt::For { body, .. } | Stmt::ForIn { body, .. } =>
            guard_has_nonreturn_control_exit(body),
        _ => false,
    })
}

fn guard_failure_returns(stmts: &[Stmt]) -> bool {
    match stmts.last() {
        Some(Stmt::Return(..)) => true,
        Some(Stmt::Block(body)) => guard_failure_returns(body),
        Some(Stmt::If { arms, otherwise: Some(fallback), .. }) => {
            !arms.is_empty()
                && arms.iter().all(|(_, body)| guard_failure_returns(body))
                && guard_failure_returns(fallback)
        }
        _ => false,
    }
}

impl Parser {
    pub fn warnings(&self) -> &[Diagnostic] { &self.warnings }

    pub fn native_readonly(toks: Vec<Token>) -> Self {
        Self::with_deferred_finals(toks)
    }

    pub(crate) fn with_deferred_finals(toks: Vec<Token>) -> Self {
        Self { allow_deferred_final: true, ..Self::new(toks) }
    }

    pub fn new(toks: Vec<Token>) -> Self {
        Parser {
            allow_deferred_final: false,
            named_literal_mode: None,
            named_literal_calls: 0,
            toks,
            i: 0,
            depth: 0,
            height: 0,
            cond: 0,
            type_names: Vec::new(),
            fixed_array_slots: false,
            in_generator: false,
            in_actor: false,
            state_loan: None,
            struct_target: false,
            scalar_vars: Vec::new(),
            scalar_owners: Default::default(),
            struct_value_bindings: None,
            pattern_constants: Default::default(),
            named_pattern_enums: Default::default(),
            pattern_array_elements: Default::default(),
            pattern_name_uses: Default::default(),
            pattern_type_spellings: Default::default(),
            pattern_type_aliases: Default::default(),
            pattern_alias_uses: Default::default(),
            warnings: Vec::new(),
            named_stage_allowed: false,
            named_stage_helpers: Vec::new(),
        }
    }

    /// Closed freestanding direct-call subset: named int/bool literals only.
    /// First parse obtains the complete declaration inventory; a second parse
    /// binds names to declaration slots before ordinary typed checking.
    /// Literal-only admission makes slot reordering evaluation-order neutral.
    pub fn parse_freestanding_named_literals(toks: Vec<Token>) -> R<Program> {
        let may_have_labels = toks.windows(3).any(|w|
            matches!(&w[0].tok, Tok::LParen | Tok::Comma)
            && matches!(&w[1].tok, Tok::Ident(_))
            && matches!(&w[2].tok, Tok::Assign | Tok::Colon));
        if !may_have_labels {
            return Self::new(toks).parse_program();
        }
        let mut first = Self::new(toks.clone());
        first.named_literal_mode = Some(NamedLiteralMode::Collect);
        let program = first.parse_program()?;
        if first.named_literal_calls == 0 {
            return Ok(program);
        }
        if !program.classes.is_empty() || !program.actors.is_empty()
            || !program.enums.is_empty() || program.actor_interface.is_some() {
            return Err(unsupported(Pos::default(), "named literals outside closed scalar functions"));
        }
        let mut signatures = std::collections::BTreeMap::new();
        for f in &program.funcs {
            if f.is_generator || !matches!(f.ret, Type::Int | Type::Bool | Type::Void)
                || f.params.iter().any(|p|p.omittable || !matches!(p.ty,Type::Int | Type::Bool)) {
                return Err(unsupported(f.pos, "named literals with non-scalar or omittable signatures"));
            }
            let names: Vec<_> = f.params.iter().map(|p|p.name.clone()).collect();
            if names.iter().collect::<std::collections::BTreeSet<_>>().len() != names.len()
                || signatures.insert(f.name.clone(), names).is_some() {
                return Err(Diagnostic::new(f.pos,"E_NAMED_LITERAL","duplicate or overloaded declaration"));
            }
        }
        let mut second = Self::new(toks);
        second.named_literal_mode = Some(NamedLiteralMode::Bind(signatures));
        second.parse_program()
    }
    pub(crate) fn enable_fixed_array_slots(&mut self) { self.fixed_array_slots = true; }

    fn peek(&self) -> &Tok {
        &self.toks[self.i].tok
    }
    fn peek_at(&self, n: usize) -> &Tok {
        &self.toks[(self.i + n).min(self.toks.len() - 1)].tok
    }
    fn pos(&self) -> Pos {
        self.toks[self.i].pos
    }
    fn advance(&mut self) -> Token {
        let t = self.toks[self.i].clone();
        if self.i < self.toks.len() - 1 {
            self.i += 1;
        }
        t
    }
    fn is_word(&self, w: &str) -> bool {
        matches!(self.peek(), Tok::Ident(s) if s == w)
    }
    fn word_at(&self, n: usize) -> Option<&str> {
        match self.peek_at(n) {
            Tok::Ident(s) => Some(s.as_str()),
            _ => None,
        }
    }
    fn eat(&mut self, t: &Tok) -> bool {
        if self.peek() == t {
            self.advance();
            true
        } else {
            false
        }
    }
    fn eat_word(&mut self, w: &str) -> bool {
        if self.is_word(w) {
            self.advance();
            true
        } else {
            false
        }
    }
    fn expect(&mut self, t: Tok, what: &str) -> R<()> {
        if self.eat(&t) {
            Ok(())
        } else {
            Err(self.expected(what))
        }
    }
    fn expect_word(&mut self, w: &str) -> R<()> {
        if self.eat_word(w) {
            Ok(())
        } else {
            Err(self.expected(&format!("'{w}'")))
        }
    }
    fn expected(&self, what: &str) -> Diagnostic {
        let found = describe(self.peek());
        let code = match (what, self.peek()) {
            (_, Tok::Eof) => "E_EOF",
            ("';'", _) => "E_SEMICOLON",
            _ => "E_SYNTAX",
        };
        Diagnostic::new(self.pos(), code, format!("expected {what}, found {found}"))
    }
    fn enter(&mut self) -> R<()> {
        self.depth += 1;
        if self.depth > MAX_DEPTH {
            return Err(Diagnostic::new(
                self.pos(),
                "E_NESTING",
                format!("nesting deeper than {MAX_DEPTH} levels"),
            ));
        }
        self.grow(1)
    }
    fn leave(&mut self) {
        self.depth -= 1;
        self.height -= 1;
    }
    /// Account for `n` more levels of tree height (one chain link or arm).
    fn grow(&mut self, n: u32) -> R<()> {
        self.height += n;
        if self.height > MAX_TREE_HEIGHT {
            return Err(Diagnostic::new(
                self.pos(),
                "E_NESTING",
                format!("expression or elif chain deeper than {MAX_TREE_HEIGHT} levels"),
            ));
        }
        Ok(())
    }

    fn ident(&mut self, what: &str) -> R<(String, Pos)> {
        let pos = self.pos();
        match self.peek().clone() {
            Tok::Ident(s) => {
                if is_reserved(&s) {
                    return Err(Diagnostic::new(
                        pos,
                        "E_RESERVED",
                        format!("'{s}' is a reserved word and cannot be used as {what}"),
                    ));
                }
                self.advance();
                Ok((s, pos))
            }
            _ => Err(self.expected(what)),
        }
    }

    // ---------------------------------------------------------------- types

    fn is_type_word(&self, n: usize) -> bool {
        matches!(
            self.word_at(n),
            Some("int" | "bool" | "boolean" | "void" | "float" | "f64" | "string" | "String")
        ) || self.word_at(n).is_some_and(|w| UNSUPPORTED_TYPES.contains(&w))
    }

    fn scalar_parameter(&mut self) -> R<String> {
        let (name, pos) = self.ident("a scalar type parameter")?;
        if matches!(name.as_str(), "int" | "bool" | "boolean" | "void" | "Option" | "Result" | "string" | "String" | "float" | "f64")
            || UNSUPPORTED_TYPES.contains(&name.as_str())
            || self.scalar_vars.iter().any(|v| v.0 == name) || self.scalar_owners.contains(&name) {
            return Err(Diagnostic::new(pos, "E_TYPE", "invalid scalar type parameter"));
        }
        Ok(name)
    }

    fn specialized_owner(&mut self, name: String) -> R<String> {
        if !self.scalar_owners.contains(&name) { return Ok(name); }
        self.expect(Tok::Lt, "explicit scalar argument")?;
        let arg = match self.word_at(0) {
            Some("int") => "int",
            Some("bool") => "bool",
            Some(n) if self.scalar_vars.iter().any(|v| v.0 == n && v.1 == Type::Int) => "int",
            Some(n) if self.scalar_vars.iter().any(|v| v.0 == n && v.1 == Type::Bool) => "bool",
            _ => return Err(self.expected("int or bool")),
        };
        self.advance();
        self.expect(Tok::Gt, "'>' after scalar argument")?;
        Ok(format!("{name}<{arg}>"))
    }

    fn parse_type(&mut self) -> R<Type> {
        self.parse_type_with_return_marker(false)
    }

    fn parse_type_with_return_marker(&mut self, allow_return_marker: bool) -> R<Type> {
        let pos = self.pos();
        let name = match self.peek() {
            Tok::Ident(s) => s.clone(),
            _ => return Err(self.expected("a type")),
        };
        self.advance();
        let ty = match name.as_str() {
            n if self.scalar_vars.iter().any(|v| v.0 == n) => {
                let v = self.scalar_vars.iter_mut().find(|v| v.0 == n).unwrap();
                v.2 = true;
                v.1
            }
            n if self.scalar_owners.contains(n) => {
                let owner = self.specialized_owner(name.clone())?;
                Type::Named(self.type_name(owner, pos))
            }
            "int" => Type::Int,
            "Array" if self.fixed_array_slots => {
                self.expect(Tok::Lt, "'<' after Array")?;
                self.expect_word("int")?;
                self.expect(Tok::Gt, "'>' after Array<int>")?;
                Type::Named(self.type_name(crate::array_slot_guest::INTERNAL.to_string(), pos))
            }
            "Option" => {
                self.expect(Tok::Lt, "'<' after Option")?;
                let inner = self.parse_type()?;
                self.expect(Tok::Gt, "'>' after Option payload")?;
                match inner {
                    Type::Int => Type::OptionInt,
                    Type::ResultIntStr => Type::OptionResultIntStr,
                    _ => return Err(Diagnostic::new(pos, "E_UNSUPPORTED_TYPE",
                        "browser ADT admits only Option<int> and Option<Result<int,string>>")),
                }
            }
            "Generator" => {
                self.expect(Tok::Lt, "'<' after Generator")?;
                let inner = self.parse_type()?;
                self.expect(Tok::Gt, "'>' after Generator item type")?;
                if inner != Type::Int {
                    return Err(Diagnostic::new(pos, "E_UNSUPPORTED_TYPE",
                        "the browser generator frontend currently recognizes only Generator<int>"));
                }
                Type::GeneratorInt
            }
            "Result" => {
                self.expect(Tok::Lt, "'<' after Result")?;
                let good = self.parse_type()?;
                self.expect(Tok::Comma, "',' between Result type arguments")?;
                let bad = self.parse_type()?;
                self.expect(Tok::Gt, "'>' after Result types")?;
                if good != Type::Int || bad != Type::Str {
                    return Err(Diagnostic::new(pos, "E_UNSUPPORTED_TYPE",
                        "browser ADT v1 admits only Result<int,string>"));
                }
                Type::ResultIntStr
            },
            "bool" | "boolean" => Type::Bool,
            "void" => Type::Void,
            "float" | "f64" => Type::Float,
            "string" | "String" => Type::Str,
            n if UNSUPPORTED_TYPES.contains(&n) => {
                return Err(Diagnostic::new(
                    pos,
                    "E_UNSUPPORTED_TYPE",
                    format!("type '{n}' is not supported by the browser compiler yet"),
                ))
            }
            "ActorRef" => {
                self.expect(Tok::Lt, "'<' after ActorRef")?;
                let (actor, apos) = self.ident("an actor name")?;
                self.expect(Tok::Gt, "'>'")?;
                Type::NamedRef(self.type_name(actor, apos))
            }
            "ActorMail" => {
                return Err(Diagnostic::new(
                    pos,
                    "E_TYPE",
                    "ActorMail<T> is only the parameter type of an actor receive handler",
                ))
            }
            n if is_reserved(n) => return Err(Diagnostic::new(pos, "E_UNKNOWN_TYPE", format!("unknown type '{n}'"))),
            // A class or enum name; the checker resolves it.
            n => Type::Named(self.type_name(n.to_string(), pos)),
        };
        // Type-position '?' is Option sugar, never formal omission or
        // expression propagation. Reuse the existing executable ADT ABI only.
        let ty = if self.eat(&Tok::Question) {
            match ty {
                Type::Int => Type::OptionInt,
                Type::ResultIntStr => Type::OptionResultIntStr,
                _ => return Err(Diagnostic::new(pos, "E_UNSUPPORTED_TYPE",
                    "type suffix '?' requires a supported Option payload in this backend")),
            }
        } else { ty };
        let return_marker = allow_return_marker && *self.peek() == Tok::Lt
            && *self.peek_at(1) == Tok::Minus;
        if !return_marker && matches!(self.peek(), Tok::Lt | Tok::LBracket | Tok::Question | Tok::Pipe) {
            return Err(unsupported(self.pos(), "generic, nested optional, union and sequence types"));
        }
        Ok(ty)
    }

    fn type_name(&mut self, name: String, pos: Pos) -> u32 {
        self.type_names.push((name, pos));
        (self.type_names.len() - 1) as u32
    }

    // ------------------------------------------------------------ top level

    /// Only the attached scalar value lowerer uses this target binding parser.
    /// Compiler-generated copy marker cannot be spelled as a source identifier.
    pub(crate) fn parse_struct_value_program(&mut self) -> R<(Program, Vec<Pos>)> {
        self.struct_target = true;
        self.struct_value_bindings = Some(Vec::new());
        let result = self.parse_program();
        self.struct_target = false;
        let bindings = self.struct_value_bindings.take().unwrap_or_default();
        Ok((result?, bindings))
    }

    pub fn parse_program(&mut self) -> R<Program> {
        Self::check_named_stage_profile(&self.toks)?;
        let mut prog = Program::default();
        let mut decls = 0usize;
        loop {
            if self.named_pattern_enum_ahead() {
                self.parse_named_pattern_enum()?;
            } else if self.is_word("const") && self.word_at(1) == Some("Pattern") {
                self.parse_pattern_constant()?;
            } else if self.is_word("type") && matches!(self.peek_at(2), Tok::Assign)
                && self.word_at(3) != Some("struct") {
                self.parse_pattern_type_alias()?;
            } else { break; }
        }
        while *self.peek() != Tok::Eof {
            if decls >= MAX_FUNCS {
                return Err(Diagnostic::new(
                    self.pos(),
                    "E_SOURCE_LIMIT",
                    format!("more than {MAX_FUNCS} top-level declarations"),
                ));
            }
            decls += 1;
            let public = self.is_word("pub");
            let at = usize::from(public);
            let start = self.pos();
            match (self.word_at(at), self.word_at(at + 1)) {
                (Some("define"), Some("class")) => {
                    self.i += at + 2;
                    prog.classes.push(self.parse_class(public)?);
                }
                (Some("define"), Some("actor")) => {
                    if public {
                        return Err(unsupported(start, "'pub' actors"));
                    }
                    self.i += 2;
                    let decl = self.parse_actor(true)?;
                    prog.actors.push(decl);
                }
                (Some("actor"), Some(w)) if w != "fnc" => {
                    if public {
                        return Err(unsupported(start, "'pub' actors"));
                    }
                    self.i += 1;
                    let decl = self.parse_actor(false)?;
                    prog.actors.push(decl);
                }
                (Some("define"), Some("enum")) => {
                    if public {
                        return Err(unsupported(start, "'pub' enums"));
                    }
                    self.i += 2;
                    prog.enums.push(self.parse_enum()?);
                }
                (Some("define"), Some(w)) => {
                    let what = match w {
                        "abstract" => "abstract classes".to_string(),
                        "pub" | "private" => {
                            "visibility after 'define' on classes, actors and enums (write 'pub define class')".to_string()
                        }
                        _ => format!("'define {w}' declarations"),
                    };
                    return Err(unsupported(self.pos(), &what));
                }
                _ => prog.funcs.push(self.parse_func()?),
            }
        }
        // Builtin spellings are not permission to erase nominal identity.
        for name in prog.classes.iter().map(|d| &d.name)
            .chain(prog.enums.iter().map(|d| &d.name))
            .chain(prog.actors.iter().map(|d| &d.name)) {
            if let Some(pos) = self.pattern_type_spellings.get(name) {
                return Err(Diagnostic::new(*pos, "E_PATTERN_TYPE",
                    "scalar pattern type spelling is shadowed by a nominal declaration"));
            }
            if name == "Pattern" {
                return Err(Diagnostic::new(self.pos(), "E_PATTERN_TYPE",
                    "Pattern is a compiler-owned compile-time category"));
            }
        }
        // The initial file-scope profile prohibits runtime escape and
        // shadowing rather than guessing at lexical binding identity.
        for (i, token) in self.toks.iter().enumerate() {
            if let Tok::Ident(name) = &token.tok {
                if self.pattern_type_aliases.contains_key(name) && !self.pattern_alias_uses.contains(&i) {
                    return Err(Diagnostic::new(token.pos, "E_PATTERN_TYPE",
                        "scalar pattern alias used outside a resolved pattern type position"));
                }
                if (self.pattern_constants.contains_key(name) || self.named_pattern_enums.contains_key(name)) && !self.pattern_name_uses.contains(&i) {
                    return Err(Diagnostic::new(token.pos, "E_PATTERN_ESCAPE",
                        "compile-time Pattern name cannot escape or be shadowed"));
                }
            }
        }
        if decls.saturating_add(self.named_stage_helpers.len()) > MAX_FUNCS {
            return Err(Diagnostic::new(self.pos(), "E_SOURCE_LIMIT", "named stage helpers exceed declaration budget"));
        }
        prog.funcs.append(&mut self.named_stage_helpers);
        prog.type_names = std::mem::take(&mut self.type_names);
        Ok(prog)
    }

    /// Parse a bounded scalar struct declaration and its grouped/chained
    /// attachments. This does not certify initialization, layout or guest execution.
    pub(crate) fn parse_struct_value_targets(&mut self) -> R<Vec<StructWithTarget>> {
        let mut decls = Vec::new();
        let mut owners = std::collections::BTreeSet::new();
        let mut pending = Vec::new();
        loop {
            if self.is_word("define") && matches!(self.word_at(1), Some("constructor" | "mtd" | "pub")) {
                // Record bounded token spans and parse once the owners are known.
                self.advance();
                let start = self.i;
                self.eat_word("pub");
                if !self.eat_word("constructor") { self.expect_word("mtd")?; }
                self.expect_word("on")?;
                let (owner, pos) = self.ident("a struct owner")?;
                while *self.peek() != Tok::LBrace {
                    if matches!(self.peek(), Tok::Eof | Tok::RBrace) || self.is_word("define") {
                        return Err(self.expected("an attached member body"));
                    }
                    self.advance();
                }
                let mut depth = 1;
                self.advance();
                while depth > 0 {
                    match self.advance().tok {
                        Tok::Eof => return Err(self.expected("'}' after member body")),
                        Tok::LBrace => depth += 1,
                        Tok::RBrace => depth -= 1,
                        _ => {}
                    }
                }
                pending.push((owner, pos, start, self.i));
                continue;
            }
            if !self.is_word("define") && !(self.is_word("type") && self.word_at(3) == Some("struct")) {
                break;
            }
            let start = self.i;
            let generic = self.is_word("define") && *self.peek_at(3) == Tok::Lt;
            let count = if generic { 2 } else { 1 };
            if decls.len() + count > 16 {
                return Err(Diagnostic::new(self.pos(), "E_SOURCE_LIMIT", "too many specialized owners"));
            }
            if let Some(name) = self.word_at(2).filter(|_| self.is_word("define")).map(str::to_owned) {
                if self.scalar_owners.contains(&name) || (generic && owners.contains(&name)) {
                    return Err(Diagnostic::new(self.pos(), "E_DUPLICATE", "duplicate nominal owner"));
                }
                if generic { self.scalar_owners.insert(name); }
            }
            for variant in 0..count {
                self.i = start;
                let decl = self.parse_struct_with_target_impl(true, generic.then_some(variant == 1))?;
                if !owners.insert(decl.name.clone()) {
                    return Err(Diagnostic::new(decl.pos, "E_DUPLICATE", "duplicate attached nominal owner"));
                }
                if self.scalar_owners.contains(&decl.name) {
                    return Err(Diagnostic::new(decl.pos, "E_DUPLICATE", "duplicate nominal owner"));
                }
                decls.push(decl);
            }
        }
        let resume = self.i;
        for (owner, pos, start, end) in pending {
            let target = decls.iter_mut().find(|d| d.name == owner)
                .ok_or_else(|| Diagnostic::new(pos, "E_TYPE", "unknown attached struct owner"))?;
            self.i = start;
            self.struct_target = true;
            self.parse_struct_attachment_member(target, true, true)?;
            self.struct_target = false;
            if self.i != end { return Err(self.expected("end of attached member")); }
        }
        self.i = resume;
        if decls.is_empty() { return Err(self.expected("a struct declaration")); }
        for decl in &decls { decl.delegation_plan()?; }
        Ok(decls)
    }

    pub fn parse_struct_with_target(&mut self) -> R<StructWithTarget> {
        self.parse_struct_with_target_impl(false, None)
    }

    fn parse_struct_with_target_impl(&mut self, allow_nominal: bool, variant: Option<bool>) -> R<StructWithTarget> {
        self.struct_target = true;
        let direct = self.eat_word("define");
        if direct { self.expect_word("struct")?; } else { self.expect_word("type")?; }
        let (name, pos) = self.ident("a struct name")?;
        if UNSUPPORTED_TYPES.contains(&name.as_str()) ||
            matches!(name.as_str(), "int" | "bool" | "boolean" | "float" | "f64" | "string" | "String" | "void") {
            return Err(Diagnostic::new(pos, "E_RESERVED_TYPE", "struct name is an intrinsic type"));
        }
        let name = if let Some(boolean) = variant {
            self.expect(Tok::Lt, "'<' after generic owner")?;
            let param = self.scalar_parameter()?;
            self.expect(Tok::Gt, "'>' after owner parameter")?;
            self.scalar_vars.push((param, if boolean { Type::Bool } else { Type::Int }, false));
            format!("{name}<{}>", if boolean { "bool" } else { "int" })
        } else { name };
        if !direct {
            self.expect(Tok::Assign, "'=' after struct name")?;
            self.expect_word("struct")?;
        }
        let keyword_body = allow_nominal && direct && self.eat_word("as");
        if !keyword_body { self.expect(Tok::LBrace, "'{' after struct")?; }
        let mut fields: Vec<(String, Type)> = Vec::new();
        while !(if keyword_body { self.eat_word("end") } else { self.eat(&Tok::RBrace) }) {
            if fields.len() >= MAX_MEMBERS {
                return Err(Diagnostic::new(self.pos(), "E_SOURCE_LIMIT", "too many struct fields"));
            }
            let ty = self.parse_type()?;
            if !(matches!(ty, Type::Int | Type::Bool) || allow_nominal && matches!(ty, Type::Named(_))) {
                return Err(unsupported(self.pos(), "unsupported attached struct field type"));
            }
            let (field, at) = self.ident("a struct field name")?;
            if fields.iter().any(|(prior, _)| prior == &field) {
                return Err(Diagnostic::new(at, "E_DUPLICATE", "duplicate struct field"));
            }
            self.expect(Tok::Semi, "';' after struct field")?;
            fields.push((field, ty));
        }
        let mut out = StructWithTarget {
            name, pos, fields, ctor_defaults: Vec::new(), method_defaults: Vec::new(),
            constructors: Vec::new(), delegations: Vec::new(), methods: Vec::new(), mutable_methods: Vec::new(),
        };
        // A fieldless nominal owner still has a direct A::make{} shape.
        if !self.is_word("with") && !allow_nominal {
            return Err(self.expected("with"));
        }
        while self.eat_word("with") {
            if *self.peek() == Tok::LBrace {
                self.advance();
                if *self.peek() == Tok::RBrace {
                    return Err(self.expected("a constructor or method inside with"));
                }
                while !self.eat(&Tok::RBrace) {
                    self.parse_struct_attachment_member(&mut out, allow_nominal, false)?;
                }
            } else {
                self.parse_struct_attachment_member(&mut out, allow_nominal, false)?;
            }
        }
        self.eat(&Tok::Semi);
        self.scalar_vars.clear();
        self.struct_target = false;
        if !allow_nominal { out.delegation_plan()?; }
        Ok(out)
    }

    /// A deliberately bounded straight-line scalar constructor proof. Do not
    /// certify arbitrary calls, control flow or effects until the value ABI
    /// and full ownership checker can establish those contracts.
    pub(crate) fn prove_struct_constructor(
        fields: &[(String, Type)], params: &[Param], body: &[Stmt], pos: Pos,
    ) -> R<()> {
        use std::collections::{BTreeMap, BTreeSet};
        fn scalar(
            e: &Expr, fields: &BTreeMap<&str, Type>, params: &BTreeMap<&str, Type>,
            initialized: &BTreeSet<&str>,
        ) -> R<Type> {
            let invalid = || Diagnostic::new(e.pos, "E_STRUCT_INIT",
                "constructor expression is not a proven initialized scalar");
            match &e.kind {
                ExprKind::Int(_) => Ok(Type::Int),
                ExprKind::Bool(_) => Ok(Type::Bool),
                ExprKind::Var(n) => params.get(n.as_str()).copied().ok_or_else(invalid),
                ExprKind::Member(base, n) if matches!(&base.kind, ExprKind::SelfRef) => {
                    if !initialized.contains(n.as_str()) {
                        return Err(Diagnostic::new(e.pos, "E_STRUCT_INIT",
                            "read of an uninitialized struct field"));
                    }
                    fields.get(n.as_str()).copied().ok_or_else(invalid)
                }
                ExprKind::Unary(op, inner) => {
                    let t = scalar(inner, fields, params, initialized)?;
                    match (op, t) {
                        (UnOp::Neg | UnOp::Plus, Type::Int) => Ok(Type::Int),
                        (UnOp::Not, Type::Bool) => Ok(Type::Bool),
                        _ => Err(invalid()),
                    }
                }
                ExprKind::Binary(op, l, r) => {
                    let l = scalar(l, fields, params, initialized)?;
                    let r = scalar(r, fields, params, initialized)?;
                    match (op, l, r) {
                        (BinOp::Add | BinOp::Sub | BinOp::Mul | BinOp::DivTrunc, Type::Int, Type::Int) => Ok(Type::Int),
                        (BinOp::Lt | BinOp::Le | BinOp::Gt | BinOp::Ge, Type::Int, Type::Int) => Ok(Type::Bool),
                        (BinOp::Eq | BinOp::Ne, Type::Int, Type::Int) |
                        (BinOp::Eq | BinOp::Ne | BinOp::And | BinOp::Or, Type::Bool, Type::Bool) => Ok(Type::Bool),
                        _ => Err(invalid()),
                    }
                }
                ExprKind::Ternary(cond, yes, no) => {
                    let c = scalar(cond, fields, params, initialized)?;
                    let y = scalar(yes, fields, params, initialized)?;
                    let n = scalar(no, fields, params, initialized)?;
                    if c == Type::Bool && y == n { Ok(y) } else { Err(invalid()) }
                }
                _ => Err(invalid()),
            }
        }
        // Each reachable fallthrough path must initialize the same fields.
        // A missing else contributes the unchanged incoming state. Reject
        // differing branch states rather than speculate on later conditions.
        fn block<'a>(
            body: &'a [Stmt], fields: &BTreeMap<&str, Type>, params: &BTreeMap<&str, Type>,
            initialized: &mut BTreeSet<&'a str>, pos: Pos,
        ) -> R<()> {
            for stmt in body {
                match stmt {
                    Stmt::FieldAssign { target, field, value, pos: at }
                        if matches!(&target.kind, ExprKind::SelfRef) => {
                        let expected = fields.get(field.as_str()).copied().ok_or_else(||
                            Diagnostic::new(*at, "E_STRUCT_INIT", "unknown struct field"))?;
                        if initialized.contains(field.as_str()) {
                            return Err(Diagnostic::new(*at, "E_STRUCT_INIT", "struct field initialized twice"));
                        }
                        if scalar(value, fields, params, initialized)? != expected {
                            return Err(Diagnostic::new(*at, "E_STRUCT_INIT", "struct field initializer type mismatch"));
                        }
                        initialized.insert(field.as_str());
                    }
                    Stmt::If { arms, otherwise, pos: at } => {
                        let mut joined = None;
                        for (condition, branch) in arms {
                            if scalar(condition, fields, params, initialized)? != Type::Bool {
                                return Err(Diagnostic::new(*at, "E_STRUCT_INIT", "constructor condition must be bool"));
                            }
                            let mut state = initialized.clone();
                            block(branch, fields, params, &mut state, *at)?;
                            if joined.as_ref().is_some_and(|prior| prior != &state) {
                                return Err(Diagnostic::new(*at, "E_STRUCT_INIT", "constructor branches initialize different fields"));
                            }
                            joined = Some(state);
                        }
                        let mut state = initialized.clone();
                        if let Some(other) = otherwise {
                            block(other, fields, params, &mut state, *at)?;
                        }
                        if joined.as_ref().is_some_and(|prior| prior != &state) {
                            return Err(Diagnostic::new(*at, "E_STRUCT_INIT", "constructor branches initialize different fields"));
                        }
                        *initialized = state;
                    }
                    _ => return Err(unsupported(pos, "constructor requires scalar assignments and bounded if branches")),
                }
            }
            Ok(())
        }
        let field_types: BTreeMap<&str, Type> = fields.iter().map(|(n,t)| (n.as_str(), *t)).collect();
        let param_types: BTreeMap<&str, Type> = params.iter().map(|p| (p.name.as_str(), p.ty)).collect();
        let mut initialized = BTreeSet::new();
        block(body, &field_types, &param_types, &mut initialized, pos)?;
        if initialized.len() != fields.len() {
            return Err(Diagnostic::new(pos, "E_STRUCT_INIT", "constructor leaves required fields uninitialized"));
        }
        Ok(())
    }

    fn parse_struct_attachment_member(&mut self, out: &mut StructWithTarget, allow_nominal: bool, external: bool) -> R<()> {
        let pos = self.pos();
        if out.methods.len() + out.constructors.len() >= MAX_MEMBERS {
            return Err(Diagnostic::new(pos, "E_SOURCE_LIMIT", "too many attached struct members"));
        }
        let public = self.eat_word("pub");
        if !public { self.eat_word("private"); }
        let mutable_receiver = self.eat_word("mut");
        let scalar_params = |ps: &[Param]| ps.iter().all(|p| matches!(p.ty, Type::Int | Type::Bool));
        let same_params = |a: &[Param], b: &[Param]| a.iter().map(|p| p.ty).eq(b.iter().map(|p| p.ty));
        if self.eat_word("constructor") {
            if external {
                self.expect_word("on")?;
                self.expect_word(&out.name)?;
                self.eat_word("with");
            }
            if mutable_receiver {
                return Err(Diagnostic::new(pos, "E_SYNTAX", "constructor cannot have a mutable receiver modifier"));
            }
            self.expect(Tok::LParen, "'(' after constructor")?;
            let (params, defaults) = self.parse_formals(false, allow_nominal)?;
            if !(scalar_params(&params) || allow_nominal && params.iter().all(|p| matches!(p.ty, Type::Int | Type::Bool | Type::Named(_)))) {
                return Err(unsupported(pos, "unsupported attached constructor parameters"));
            }
            if out.constructors.iter().zip(&out.ctor_defaults).any(|((_, ctor), d)|
                same_params(&ctor.params, &params) && d.same_shape(&defaults)) {
                return Err(Diagnostic::new(pos, "E_DUPLICATE", "duplicate struct constructor signature"));
            }
            let delegated = *self.peek() == Tok::LBrace && self.word_at(1) == Some("constructor");
            let (mut body, delegate) = if delegated {
                if !allow_nominal { return Err(unsupported(pos, "delegation outside attached value guest profile")); }
                self.expect(Tok::LBrace, "'{'")?;
                self.expect_word("constructor")?;
                let args = self.parse_args()?;
                self.expect(Tok::Semi, "';' after delegation")?;
                self.expect(Tok::RBrace, "'}' immediately after delegation")?;
                (Vec::new(), Some(args))
            } else { (self.parse_block()?, None) };
            defaults.rewrite(&params, &mut body)?;
            if delegate.is_none() && (!allow_nominal || (scalar_params(&params) && out.fields.iter().all(|(_, t)| matches!(t, Type::Int | Type::Bool)))) {
                Self::prove_struct_constructor(&out.fields, &defaults.physical(&params, pos)?, &body, pos)?;
            }
            out.ctor_defaults.push(defaults);
            out.constructors.push((public, Constructor { pos, params, body }));
            out.delegations.push(delegate);
        } else if self.eat_word("mtd") {
            if external {
                self.expect_word("on")?;
                self.expect_word(&out.name)?;
            }
            let prefixed = if self.return_first_marker_here() {
                // The bounded profile accepts scalar return types only.
                // Consume the scalar token before the contextual <- marker,
                // without letting the generic-type suffix parser see '<'.
                let ty = match self.word_at(0) {
                    Some("int") => Type::Int,
                    Some("bool" | "boolean") => Type::Bool,
                    Some("void") => Type::Void,
                    _ => return Err(unsupported(self.pos(), "non-scalar attached method return type")),
                };
                self.advance();
                self.consume_return_first_marker()?;
                Some(ty)
            } else { None };
            let (name, pos) = self.ident("a method name")?;
            let scope = self.scalar_vars.len();
            if allow_nominal && prefixed.is_none() && self.eat(&Tok::Lt) {
                loop {
                    let var = self.scalar_parameter()?;
                    self.scalar_vars.push((var, Type::Int, false));
                    if self.scalar_vars.len() - scope > 2 {
                        return Err(Diagnostic::new(pos, "E_SOURCE_LIMIT", "at most two method type parameters"));
                    }
                    if !self.eat(&Tok::Comma) { break; }
                }
                self.expect(Tok::Gt, "'>' after method parameters")?;
            }
            // Replay only the signature and body. Concrete variants pass through
            // the same declaration collision, type, default and layout checks.
            let start = self.i;
            let variants = 1usize << (self.scalar_vars.len() - scope);
            if out.methods.len() + out.constructors.len() + variants > MAX_MEMBERS {
                return Err(Diagnostic::new(pos, "E_SOURCE_LIMIT", "too many specialized members"));
            }
            for bits in 0..variants {
                self.i = start;
                for (i, v) in self.scalar_vars[scope..].iter_mut().enumerate() {
                    v.1 = if bits & (1 << i) == 0 { Type::Int } else { Type::Bool };
                    v.2 = false;
                }
                self.expect(Tok::LParen, "'(' after method name")?;
                let (params, defaults) = self.parse_formals(false, allow_nominal)?;
                if self.scalar_vars[scope..].iter().any(|v| !v.2) {
                    return Err(Diagnostic::new(pos, "E_TYPE", "uninferable type parameter"));
                }
                let ret = if let Some(ty) = prefixed {
                    if matches!(self.peek(), Tok::Colon | Tok::Arrow) {
                        return Err(Diagnostic::new(pos, "E_SYNTAX", "duplicate return type"));
                    }
                    ty
                } else {
                    if !(self.eat(&Tok::Colon) || self.eat(&Tok::Arrow)) {
                        return Err(self.expected("':' or '->' before attached method return type"));
                    }
                    self.parse_type()?
                };
                if !scalar_params(&params) || !matches!(ret, Type::Int | Type::Bool | Type::Void) {
                    return Err(unsupported(pos, "non-scalar attached method signature"));
                }
                if out.methods.iter().zip(&out.method_defaults).any(|(m,d)|
                    m.name == name && same_params(&m.params, &params) && d.same_shape(&defaults)) {
                    return Err(Diagnostic::new(pos, "E_DUPLICATE", "duplicate attached method signature"));
                }
                let mut body = self.parse_block()?;
                defaults.rewrite(&params, &mut body)?;
                if mutable_receiver { out.mutable_methods.push(out.methods.len()); }
                out.method_defaults.push(defaults);
                out.methods.push(Method { name: name.clone(), pos, public, is_static: false, mutable_receiver: false, params, ret, body });
            }
            self.scalar_vars.truncate(scope);
        } else {
            return Err(self.expected("an attached constructor or mtd"));
        }
        Ok(())
    }

    /// After `define class`: `Name as { class_member } end`.
    fn parse_class(&mut self, public: bool) -> R<ClassDecl> {
        let (name, pos) = self.ident("a class name")?;
        self.decl_head("class")?;
        self.expect_word("as")?;
        let m = self.parse_members(&name, false, "end")?;
        Ok(ClassDecl {
            name,
            pos,
            public,
            fields: m.fields,
            ctor: m.ctor,
            methods: m.methods,
        })
    }

    /// After `define actor` (`defined`) or a bare `actor`.
    fn parse_actor(&mut self, defined: bool) -> R<ActorDecl> {
        let (name, pos) = self.ident("an actor name")?;
        self.decl_head("actor")?;
        // The existing executable ActorMail<T> handler determines the actual
        // mailbox type. A v1 receives T header may only make that fact
        // explicit, never widen it or create an unverified second ingress.
        let declared_receives = if self.eat_word("receives") {
            if self.is_word("never") {
                return Err(Diagnostic::new(
                    self.pos(), "E_UNSUPPORTED",
                    "receives never requires a separately authenticated CONTROL-only runtime",
                ));
            }
            Some(self.parse_type()?)
        } else {
            None
        };
        // The sends type is an upper bound on outbound DATA payloads; the
        // typed checker audits all reachable statically resolved send sites.
        // Never is a distinct application-DATA effect, NOT Type::Void.
        // An omitted clause still means inferred effect, not Any.
        let sends = if self.eat_word("sends") {
            if self.eat_word("never") {
                Some(ActorSendEffect::Never)
            } else {
                let ty = self.parse_type()?;
                if ty == Type::Void {
                    return Err(Diagnostic::new(self.pos(), "E_ACTOR_SEND_CONTRACT",
                        "sends void is invalid; use sends never for an empty application effect"));
                }
                Some(ActorSendEffect::Payload(ty))
            }
        } else {
            None
        };
        if self.is_word("receives") || self.is_word("sends") {
            return Err(Diagnostic::new(self.pos(), "E_ACTOR_CONTRACT",
                "duplicate or out-of-order actor contract clause"));
        }
        // Pipeline emits is a different effect and has no checked lowering.
        if self.is_word("emits") {
            return Err(Diagnostic::new(self.pos(), "E_UNSUPPORTED",
                "actor emits pipeline effect has no checked lowering"));
        }
        let close = if defined {
            self.expect_word("as")?;
            "end"
        } else if self.eat(&Tok::LBrace) {
            "}"
        } else {
            "end"
        };
        self.in_actor = true;
        let members = self.parse_members(&name, true, close);
        self.in_actor = false;
        let m = members?;
        if let Some(method) = m.methods.iter().find(|m| m.name == "handle_state") {
            return Err(Diagnostic::new(method.pos, "E_SEALED",
                "handle_state is built into every actor and cannot be redefined"));
        }
        if let Some(method) = m.methods.iter().find(|m| m.name == "take_init") {
            return Err(take_init_error(method.pos));
        }
        if let Some(method) = m.methods.iter().find(|m| m.name == "on_start") {
            return Err(Diagnostic::new(method.pos, "E_ACTOR",
                "on_start runs when the actor starts; declare it as on_start(): void { ... }"));
        }
        let start = match (m.start, m.values) {
            (Some(start), None) if start.data.is_none() => Some(start),
            (Some(start), Some((_, values))) if start.data.is_some() => Some(Start { values, ..start }),
            (Some(start), _) => return Err(take_init_error(start.pos)),
            (None, Some((pos, _))) => return Err(take_init_error(pos)),
            (None, None) => None,
        };
        if let (None, Some(f)) = (&start, m.fields.iter().find(|f| f.mode == FieldMode::ActorStart)) {
            return Err(unsupported(f.pos, "fields without an initializer"));
        }
        if let Some(expected) = declared_receives {
            match &m.receive {
                Some(handler) if handler.payload == expected => {}
                Some(_) => return Err(Diagnostic::new(
                    pos, "E_ACTOR_RECEIVES", "actor receives header disagrees with concrete ActorMail<T>",
                )),
                None => return Err(Diagnostic::new(
                    pos, "E_ACTOR_RECEIVES", "typed actor requires a matching receive(ActorMail<T>) handler",
                )),
            }
        }
        Ok(ActorDecl {
            name,
            pos,
            receives: declared_receives,
            sends,
            fields: m.fields,
            receive: m.receive,
            start,
            methods: m.methods,
        })
    }

    /// Generic parameters and inheritance clauses are outside the subset.
    fn decl_head(&mut self, kind: &str) -> R<()> {
        if *self.peek() == Tok::Lt {
            return Err(unsupported(self.pos(), &format!("generic {kind}es")));
        }
        if let Some(w @ ("extends" | "implements" | "impl" | "conforms")) = self.word_at(0) {
            return Err(unsupported(self.pos(), &format!("'{w}' on a {kind}")));
        }
        Ok(())
    }

    /// After `define enum`: `Name as Variant { Variant } end`.
    fn parse_enum(&mut self) -> R<EnumDecl> {
        let (name, pos) = self.ident("an enum name")?;
        self.decl_head("enum")?;
        self.expect_word("as")?;
        let mut variants: Vec<(String, Pos)> = Vec::new();
        while !self.eat_word("end") {
            if variants.len() >= MAX_MEMBERS {
                return Err(Diagnostic::new(
                    self.pos(),
                    "E_SOURCE_LIMIT",
                    format!("more than {MAX_MEMBERS} enum variants"),
                ));
            }
            let (v, vpos) = self.ident("an enum variant or 'end'")?;
            match self.peek() {
                Tok::LParen => return Err(unsupported(self.pos(), "enum variants with payloads")),
                Tok::Assign => return Err(unsupported(self.pos(), "enum variants with explicit values")),
                Tok::Comma => return Err(self.expected("an enum variant on its own line")),
                _ => {}
            }
            if variants.iter().any(|(w, _)| *w == v) {
                return Err(Diagnostic::new(
                    vpos,
                    "E_DUPLICATE",
                    format!("duplicate variant '{v}' in enum '{name}'"),
                ));
            }
            variants.push((v, vpos));
        }
        if variants.is_empty() {
            return Err(Diagnostic::new(
                pos,
                "E_SYNTAX",
                format!("enum '{name}' needs at least one variant"),
            ));
        }
        Ok(EnumDecl { name, pos, variants })
    }

    fn at_close(&self, close: &str) -> bool {
        if close == "}" {
            *self.peek() == Tok::RBrace
        } else {
            self.is_word(close)
        }
    }

    /// Class or actor members up to and including `close` (`end` or `}`).
    fn parse_members(&mut self, owner: &str, actor: bool, close: &str) -> R<Members> {
        let kind = if actor { "actor" } else { "class" };
        let mut m = Members::default();
        let mut count = 0usize;
        loop {
            if self.at_close(close) {
                self.advance();
                break;
            }
            if *self.peek() == Tok::Eof {
                return Err(self.expected(&format!("'{close}' to close {kind} '{owner}'")));
            }
            count += 1;
            if count > MAX_MEMBERS {
                return Err(Diagnostic::new(
                    self.pos(),
                    "E_SOURCE_LIMIT",
                    format!("more than {MAX_MEMBERS} members in {kind} '{owner}'"),
                ));
            }
            if *self.peek() == Tok::At {
                return Err(unsupported(self.pos(), "annotations"));
            }
            let mpos = self.pos();
            let public = if self.eat_word("pub") {
                true
            } else {
                self.eat_word("private");
                false
            };
            // Admit the inert susp marker on an actor's attached receive
            // entrypoint. Any actually suspended body must still be rejected.
            if actor && self.is_word("suspends") && self.word_at(1) == Some("receive")
                && *self.peek_at(2) == Tok::LParen
            {
                self.advance();
            }
            let word = self.word_at(0).map(str::to_owned);
            match word.as_deref() {
                Some("static") => {
                    if actor {
                        return Err(unsupported(self.pos(), "static functions in actors"));
                    }
                    self.advance();
                    if let Some(w @ ("async" | "structural")) = self.word_at(0) {
                        return Err(unsupported(self.pos(), &format!("'{w}' static functions")));
                    }
                    self.expect_word("fnc")?;
                    let method = self.parse_method(public, true)?;
                    m.methods.push(method);
                }
                Some("constructor") => {
                    if actor {
                        return Err(Diagnostic::new(
                            self.pos(),
                            "E_ACTOR",
                            "actors do not declare constructors; initialize its fields in a state block",
                        ));
                    }
                    if m.ctor.is_some() {
                        return Err(Diagnostic::new(
                            self.pos(),
                            "E_DUPLICATE",
                            format!("class '{owner}' may declare at most one constructor"),
                        ));
                    }
                    self.advance();
                    self.expect(Tok::LParen, "'('")?;
                    let params = self.parse_params(false)?;
                    let body = self.parse_block()?;
                    m.ctor = Some(Constructor { pos: mpos, params, body });
                }
                Some("final") => {
                    self.advance();
                    if matches!(self.peek(), Tok::Ident(_)) && *self.peek_at(1) == Tok::Colon {
                        let f = self.parse_named_field(public, actor)?;
                        m.fields.push(f);
                    } else if actor {
                        return Err(self.expected("'name: type' after 'final' in an actor"));
                    } else {
                        let mutable = self.eat_word("mut");
                        let f = self.parse_type_first_field_inner(public, FieldMode::Final,
                            self.allow_deferred_final && !mutable)?;
                        m.fields.push(f.field);
                    }
                }
                Some("mut") if !actor && self.word_at(1) == Some("mtd") => {
                    self.advance();
                    self.expect_word("mtd")?;
                    let mut method = self.parse_method(public, false)?;
                    method.mutable_receiver = true;
                    m.methods.push(method);
                }
                Some("mut") if !actor => {
                    self.advance();
                    let f = self.parse_type_first_field(public, FieldMode::Constructor)?;
                    m.fields.push(f.field);
                }
                Some("state") if actor && *self.peek_at(1) == Tok::LBrace => {
                    self.advance();
                    self.advance();
                    while *self.peek() != Tok::RBrace {
                        let w = match self.word_at(0) {
                            Some(w @ ("let" | "val")) => w.to_owned(),
                            Some("pub") => {
                                return Err(Diagnostic::new(
                                    self.pos(),
                                    "E_SEALED",
                                    "actor state is never public; a field is 'let' or 'val' in the state block",
                                ));
                            }
                            _ => return Err(self.expected("'let' or 'val' in a state block")),
                        };
                        let f = self.parse_declared_field(&w, false, true)?;
                        m.fields.push(f);
                    }
                    self.advance();
                }
                Some("let" | "val" | "var") if actor => {
                    return Err(Diagnostic::new(
                        mpos,
                        "E_ACTOR_FIELD",
                        "an actor keeps its fields in a state block: state { let int count = 0; }",
                    ));
                }
                Some(w @ ("let" | "val" | "const")) => {
                    let w = w.to_owned();
                    let f = self.parse_declared_field(&w, public, actor)?;
                    m.fields.push(f);
                }
                Some("fnc") => {
                    self.advance();
                    let method = self.parse_method(public, false)?;
                    m.methods.push(method);
                }
                Some("method")
                    if matches!(self.peek_at(1), Tok::Ident(_))
                        && matches!(self.peek_at(2), Tok::LParen | Tok::Lt) =>
                {
                    return Err(Diagnostic::new(self.pos(), "E_SYNTAX", "obsolete method introducer; use mtd"));
                }
                Some("mtd")
                    if matches!(self.peek_at(1), Tok::Ident(_))
                        && matches!(self.peek_at(2), Tok::LParen | Tok::Lt) =>
                {
                    // Contextual marker: a bare mtd() or method() is a name.
                    self.advance();
                    let method = self.parse_method(public, false)?;
                    m.methods.push(method);
                }
                Some(w @ ("async" | "suspend" | "suspends" | "structural" | "abstract" | "nlex" | "shared")) => {
                    return Err(unsupported(self.pos(), &format!("'{w}' members")));
                }
                Some("receive") if actor && *self.peek_at(1) == Tok::LParen => {
                    if public {
                        return Err(Diagnostic::new(
                            mpos,
                            "E_ACTOR",
                            format!("receive handler '{owner}.receive' is actor-local and cannot be pub"),
                        ));
                    }
                    if m.receive.is_some() {
                        return Err(Diagnostic::new(
                            self.pos(),
                            "E_DUPLICATE",
                            format!("actor '{owner}' already declares receive"),
                        ));
                    }
                    let r = self.parse_receive(owner)?;
                    m.receive = Some(r);
                }
                Some("init") if actor && *self.peek_at(1) == Tok::LBrace => {
                    if m.values.is_some() {
                        return Err(Diagnostic::new(mpos, "E_INIT_DUPLICATE",
                            format!("actor '{owner}' already declares init")));
                    }
                    self.advance();
                    let values = self.parse_start_schema()?;
                    m.values = Some((mpos, values));
                }
                Some("on_start") if actor && *self.peek_at(1) == Tok::LParen => {
                    if public {
                        return Err(Diagnostic::new(mpos, "E_ACTOR", "on_start cannot be pub"));
                    }
                    if m.start.is_some() {
                        return Err(Diagnostic::new(mpos, "E_DUPLICATE",
                            format!("actor '{owner}' already declares on_start")));
                    }
                    let start = self.parse_on_start()?;
                    m.start = Some(start);
                }
                Some(_) if *self.peek_at(1) == Tok::LParen => {
                    let method = self.parse_method(public, false)?;
                    m.methods.push(method);
                }
                Some(_) if *self.peek_at(1) == Tok::Colon && !actor => {
                    let f = self.parse_named_field(public, actor)?;
                    m.fields.push(f);
                }
                Some(_) if matches!(self.peek_at(1), Tok::Ident(_)) && !actor => {
                    let f = self.parse_type_first_field(public, FieldMode::Constructor)?;
                    m.fields.push(f.field);
                }
                _ => {
                    return Err(self.expected(if actor {
                        "an actor member (field, method or receive)"
                    } else {
                        "a class member (field, constructor or method)"
                    }))
                }
            }
        }
        Ok(m)
    }

    /// A field that starts with `let`, `val` or `const`; the parser is at that word.
    fn parse_declared_field(&mut self, word: &str, public: bool, actor: bool) -> R<Field> {
        let mode = match (word, actor) {
            ("let", true) => FieldMode::ActorState,
            ("let", false) => FieldMode::Constructor,
            _ => FieldMode::Final,
        };
        self.advance();
        let referent_mutable = self.is_word("mut") && word != "val";
        if referent_mutable { self.advance(); }
        if matches!(self.peek(), Tok::Ident(_)) && *self.peek_at(1) == Tok::Colon {
            return Err(self.expected("a field type before the field name"));
        }
        let mut f = self.parse_type_first_field(public, mode)?;
        f.field.referent_mutable = referent_mutable;
        f.field.fixed_val = word == "val";
        if f.init_was_colon {
            return Err(Diagnostic::new(
                f.field.init.pos,
                "E_SYNTAX",
                "a 'let'/'val'/'const' field initializer uses '='",
            ));
        }
        Ok(f.field)
    }

    /// `name: type [= expr]` (immutable field).
    fn parse_named_field(&mut self, public: bool, _actor: bool) -> R<Field> {
        let (name, pos) = self.ident("a field name")?;
        self.expect(Tok::Colon, "':'")?;
        let ty = self.parse_type()?;
        if !self.eat(&Tok::Assign) {
            return Err(unsupported(self.pos(), "fields without an initializer"));
        }
        let init = self.parse_expr()?;
        self.terminator()?;
        Ok(Field {
            name,
            pos,
            ty,
            public,
            mode: FieldMode::Final,
            referent_mutable: false,
            fixed_val: false,
            init,
        })
    }

    /// `type name (":" | "=") expr`.
    fn parse_type_first_field(&mut self, public: bool, mode: FieldMode) -> R<TypeFirstField> {
        self.parse_type_first_field_inner(public, mode, false)
    }

    fn parse_type_first_field_inner(&mut self, public: bool, mode: FieldMode, deferred: bool) -> R<TypeFirstField> {
        let ty = self.parse_type()?;
        let (name, pos) = self.ident("a field name")?;
        if deferred && ty == Type::Int && self.eat(&Tok::Semi) {
            return Ok(TypeFirstField {
                field: Field {
                    name, pos, ty, public, mode: FieldMode::DeferredFinal,
                    referent_mutable: false, fixed_val: false,
                    // Field requires an expression slot. This sentinel must never be lowered.
                    init: Expr { kind: ExprKind::SelfRef, pos },
                },
                init_was_colon: false,
            });
        }
        // `let int count;` in an actor: on_start gives the first value.
        let zero = match ty {
            Type::Int => Some(ExprKind::Int(Some(0))),
            Type::Bool => Some(ExprKind::Bool(false)),
            _ => None,
        };
        if let (FieldMode::ActorState, Tok::Semi, Some(kind)) = (mode, self.peek(), zero) {
            self.advance();
            return Ok(TypeFirstField {
                field: Field {
                    name, pos, ty, public, mode: FieldMode::ActorStart,
                    referent_mutable: false, fixed_val: false,
                    init: Expr { kind, pos },
                },
                init_was_colon: false,
            });
        }
        let init_was_colon = if self.eat(&Tok::Colon) {
            true
        } else if self.eat(&Tok::Assign) {
            false
        } else {
            return Err(unsupported(self.pos(), "fields without an initializer"));
        };
        let init = self.parse_expr()?;
        self.terminator()?;
        Ok(TypeFirstField {
            field: Field {
                name,
                pos,
                ty,
                public,
                mode,
                referent_mutable: false,
                fixed_val: false,
                init,
            },
            init_was_colon,
        })
    }

    /// Method head after any `fnc`/`method`/`static fnc` keyword.
    fn parse_method(&mut self, public: bool, is_static: bool) -> R<Method> {
        let (name, pos) = self.ident("a method name")?;
        if *self.peek() == Tok::Lt {
            return Err(unsupported(self.pos(), "generic methods"));
        }
        self.expect(Tok::LParen, "'('")?;
        if self.is_word("self") {
            return Err(unsupported(self.pos(), "explicit 'self' receivers"));
        }
        let params = self.parse_params(false)?;
        if *self.peek() == Tok::LParen {
            return Err(unsupported(self.pos(), "curried method parameter lists"));
        }
        let ret = self.parse_return_spec()?;
        if *self.peek() != Tok::LBrace {
            return Err(unsupported(self.pos(), "methods without a body"));
        }
        let body = self.parse_block()?;
        Ok(Method {
            name,
            pos,
            public,
            is_static,
            mutable_receiver: false,
            params,
            ret,
            body,
        })
    }

    /// `receive ( ActorMail < T > name ) [ : void ] block`.
    /// After `init`: `{ int a; int b; }`.
    fn parse_start_schema(&mut self) -> R<Vec<String>> {
        self.expect(Tok::LBrace, "'{'")?;
        let mut values: Vec<String> = Vec::new();
        while !self.eat(&Tok::RBrace) {
            let tpos = self.pos();
            if self.parse_type()? != Type::Int {
                return Err(Diagnostic::new(tpos, "E_INIT_TYPE", "starting values may only be int yet"));
            }
            let (name, pos) = self.ident("the name of a starting value")?;
            if values.contains(&name) {
                return Err(Diagnostic::new(pos, "E_INIT_DUPLICATE",
                    format!("init already declares '{name}'")));
            }
            if values.len() == MAX_START_VALUES {
                return Err(Diagnostic::new(pos, "E_INIT_LIMIT",
                    format!("more than {MAX_START_VALUES} starting values")));
            }
            values.push(name);
            self.expect(Tok::Semi, "';' after the starting value")?;
        }
        if values.is_empty() {
            return Err(Diagnostic::new(self.pos(), "E_INIT_SCHEMA", "init declares no starting value"));
        }
        Ok(values)
    }

    /// `on_start(): void { ... }`. A leading `const name = self.take_init();`
    /// is part of its head here, so no other place can take the values.
    fn parse_on_start(&mut self) -> R<Start> {
        let pos = self.pos();
        self.advance();
        self.expect(Tok::LParen, "'('")?;
        self.expect(Tok::RParen, "')' because on_start takes no parameters")?;
        if self.parse_return_spec()? != Type::Void {
            return Err(Diagnostic::new(pos, "E_TYPE", "on_start must return void"));
        }
        self.expect(Tok::LBrace, "'{'")?;
        self.enter()?;
        let takes = |p: &Self, at: usize| {
            *p.peek_at(at) == Tok::Assign && p.word_at(at + 1) == Some("self")
                && *p.peek_at(at + 2) == Tok::Dot && p.word_at(at + 3) == Some("take_init")
        };
        let mut data = None;
        if (self.is_word("const") || self.is_word("val")) && takes(self, 2) {
            self.advance();
            data = Some(self.ident("a name for the starting values")?.0);
            for _ in 0..4 {
                self.advance();
            }
            for t in [Tok::LParen, Tok::RParen, Tok::Semi] {
                if !self.eat(&t) {
                    return Err(take_init_error(self.pos()));
                }
            }
        }
        let mut body = Vec::new();
        while *self.peek() != Tok::RBrace {
            if *self.peek() == Tok::Eof {
                return Err(self.expected("'}'"));
            }
            self.parse_stmt_into(&mut body)?;
        }
        self.advance();
        self.leave();
        Ok(Start { pos, values: Vec::new(), data, body })
    }

    /// After `spawn A()`: `with { init { name = expr; ... } }`.
    fn parse_spawn_options(&mut self) -> R<Vec<StartValue>> {
        self.expect(Tok::LBrace, "'{' after 'with'")?;
        let mut values: Vec<StartValue> = Vec::new();
        let mut seen = false;
        let duplicate = |pos, name: &str| Diagnostic::new(pos, "E_SPAWN_OPTION_DUPLICATE",
            format!("'{name}' is given twice"));
        while !self.eat(&Tok::RBrace) {
            if self.is_word("schedule") || self.is_word("resources") {
                return Err(unsupported(self.pos(), "the spawn options 'schedule' and 'resources'"));
            }
            let pos = self.pos();
            self.expect_word("init")?;
            if std::mem::replace(&mut seen, true) {
                return Err(duplicate(pos, "init"));
            }
            self.expect(Tok::LBrace, "'{' after 'init'")?;
            while !self.eat(&Tok::RBrace) {
                let (name, pos) = self.ident("the name of a starting value")?;
                if values.iter().any(|v| v.name == name) {
                    return Err(duplicate(pos, &name));
                }
                self.expect(Tok::Assign, "'=' after the starting value's name")?;
                if *self.peek() == Tok::LBracket {
                    return Err(Diagnostic::new(self.pos(), "E_INIT_TYPE", "starting values may only be int yet"));
                }
                let value = self.parse_expr()?;
                self.expect(Tok::Semi, "';' after the starting value")?;
                if values.len() == MAX_START_VALUES {
                    return Err(Diagnostic::new(pos, "E_INIT_LIMIT",
                        format!("more than {MAX_START_VALUES} starting values")));
                }
                values.push(StartValue { name, pos, value });
            }
        }
        Ok(values)
    }

    fn parse_receive(&mut self, owner: &str) -> R<Receive> {
        let pos = self.pos();
        self.advance();
        self.expect(Tok::LParen, "'('")?;
        if !self.is_word("ActorMail") {
            return Err(Diagnostic::new(
                self.pos(),
                "E_TYPE",
                format!("actor mailbox handler '{owner}.receive' parameter must be ActorMail<T>"),
            ));
        }
        self.advance();
        if *self.peek() != Tok::Lt {
            return Err(Diagnostic::new(
                self.pos(),
                "E_TYPE",
                "ActorMail requires an explicit payload type, for example ActorMail<int>",
            ));
        }
        self.advance();
        let payload = self.parse_type()?;
        self.expect(Tok::Gt, "'>'")?;
        let (mail, _) = self.ident("a mail parameter name")?;
        if *self.peek() == Tok::Comma {
            return Err(Diagnostic::new(
                self.pos(),
                "E_TYPE",
                format!("actor mailbox handler '{owner}.receive' takes exactly one ActorMail<T> parameter"),
            ));
        }
        self.expect(Tok::RParen, "')'")?;
        if self.parse_return_spec()? != Type::Void {
            return Err(Diagnostic::new(
                pos,
                "E_TYPE",
                format!("actor mailbox handler '{owner}.receive' must return void"),
            ));
        }
        let body = self.parse_block()?;
        Ok(Receive { pos, mail, payload, body })
    }

    /// grammar.ebnf: `return_spec = [ ( ":" | "->" ) type_ref ]`.
    fn parse_return_spec(&mut self) -> R<Type> {
        if self.eat(&Tok::Colon) || self.eat(&Tok::Arrow) {
            self.parse_type()
        } else {
            Ok(Type::Void)
        }
    }

    /// Parameters after `(` up to and including `)`.
    fn parse_params(&mut self, allow_omittable: bool) -> R<Vec<Param>> {
        Ok(self.parse_formals(allow_omittable, false)?.0)
    }

    fn parse_formals(&mut self, allow_omittable: bool, attached: bool) -> R<(Vec<Param>, SlotDefaults)> {
        let mut defaults = SlotDefaults::default();
        let mut params: Vec<Param> = Vec::new();
        if *self.peek() != Tok::RParen {
            loop {
                if params.len() >= MAX_PARAMS {
                    return Err(Diagnostic::new(
                        self.pos(),
                        "E_SOURCE_LIMIT",
                        format!("more than {MAX_PARAMS} parameters"),
                    ));
                }
                let p = self.parse_param(allow_omittable, attached, params.len(), &mut defaults)?;
                if params.iter().any(|q| q.name == p.name) {
                    return Err(Diagnostic::new(
                        p.pos,
                        "E_DUPLICATE",
                        format!("duplicate parameter name '{}'", p.name),
                    ));
                }
                params.push(p);
                if !self.eat(&Tok::Comma) {
                    break;
                }
            }
        }
        self.expect(Tok::RParen, "')'")?;
        Ok((params, defaults))
    }

    /// The restricted browser frontend accepts scalar return-first headers.
    /// The marker is contextual; a separated '< -' is *not* a declaration.
    fn return_first_marker_here(&self) -> bool {
        if !matches!(self.peek(), Tok::Ident(_)) {
            return false;
        }
        if *self.peek_at(1) == Tok::Bullet {
            return true;
        }
        if *self.peek_at(1) == Tok::Lt && *self.peek_at(2) == Tok::Minus {
            let left = self.toks[(self.i + 1).min(self.toks.len() - 1)].pos;
            let right = self.toks[(self.i + 2).min(self.toks.len() - 1)].pos;
            return left.line == right.line && right.col == left.col + 1;
        }
        false
    }

    fn consume_return_first_marker(&mut self) -> R<()> {
        if self.eat(&Tok::Bullet) {
            return Ok(());
        }
        if *self.peek() == Tok::Lt && *self.peek_at(1) == Tok::Minus {
            let lt = self.pos();
            let minus = self.toks[(self.i + 1).min(self.toks.len() - 1)].pos;
            if lt.line != minus.line || minus.col != lt.col + 1 {
                return Err(Diagnostic::new(minus, "E_SYNTAX",
                    "return-first '<-' must be contiguous"));
            }
            self.advance();
            self.advance();
            return Ok(());
        }
        Err(self.expected("return-first '<-' or U+2022 '•'"))
    }

    fn parse_return_first_body(&mut self) -> R<Vec<Stmt>> {
        if *self.peek() == Tok::LBrace {
            return self.parse_block();
        }
        // Explicit begin/end and bare statements/end use ordinary statement
        // semantics, with no implicit return from the last expression.
        self.eat_word("begin");
        let statements = self.parse_stmts_until(&["end"])?;
        self.expect_word("end")?;
        self.eat(&Tok::Dot);
        self.eat(&Tok::Semi);
        Ok(statements)
    }

    fn parse_func(&mut self) -> R<Func> {
        if *self.peek() == Tok::At {
            return Err(unsupported(self.pos(), "annotations"));
        }
        let start = self.pos();
        self.eat_word("pub");
        // Negative markers are contextual in named callable headers only.
        // Do not reserve ordinary identifiers or change the existing
        // header-level positive suspension profile in this bounded pilot.
        let negative = |w: Option<&str>| matches!(w, Some("nos" | "nosusp"));
        let color = |w: Option<&str>| negative(w) || w == Some("suspends");
        if negative(self.word_at(0)) &&
            (matches!(self.word_at(1), Some("fnc" | "routine")) || color(self.word_at(1))) {
            self.advance();
            if color(self.word_at(0)) {
                return Err(Diagnostic::new(self.pos(), "E_DUPLICATE_EFFECT",
                    "conflicting or duplicate suspension color"));
            }
        } else if self.is_word("suspends") && color(self.word_at(1)) {
            self.advance();
            return Err(Diagnostic::new(self.pos(), "E_DUPLICATE_EFFECT",
                "conflicting or duplicate suspension color"));
        }
        // Header-level susp does not make unsupported await/resume code legal.
        let _susp = self.eat_word("suspends");
        if self.is_word("private") {
            return Err(unsupported(self.pos(), "'private' visibility"));
        }
        for m in [
            "async",
            "suspend",
            "suspends",
            "nlex",
            "abstract",
            "structural",
            "static",
            "generator",
        ] {
            if self.is_word(m) {
                return Err(unsupported(self.pos(), &format!("'{m}' callables")));
            }
        }
        let ordinary_fnc = self.eat_word("fnc");
        let named_keyword = ordinary_fnc || self.eat_word("routine");
        // At file root, mtd on a return-first header is receiverless.
        // Explicit receiver declarations stay on their existing target path.
        let wrapped_mtd = self.is_word("mtd") && *self.peek_at(1) == Tok::Lt
            && self.toks.get(self.i + 1).is_some_and(|next| {
                let marker = self.pos();
                next.pos.line != marker.line || next.pos.col != marker.col + 3
            });
        let explicit_mtd = !named_keyword && self.is_word("mtd")
            && (wrapped_mtd || (*self.peek_at(1) != Tok::Lt && !self.return_first_marker_here()));
        if explicit_mtd { self.advance(); }
        let return_first = self.return_first_marker_here();
        if !named_keyword && !return_first && *self.peek() != Tok::Lt {
            if let Some(w) = self.word_at(0) {
                if UNSUPPORTED_STMT.contains(&w) || matches!(w, "val" | "let" | "const") {
                    return Err(unsupported(self.pos(), &format!("top-level '{w}'")));
                }
            }
            return Err(Diagnostic::new(
                self.pos(),
                "E_TOPLEVEL",
                format!("expected a 'fnc' or return-first declaration, found {}", describe(self.peek())),
            ));
        }
        let is_generator = if named_keyword && *self.peek() == Tok::Star {
            self.advance();
            self.expect_word("gen")?;
            true
        } else {
            false
        };
        let angle_type = self.eat(&Tok::Lt);
        let mut angle_separator = false;
        let prefix_type = if angle_type {
            let ty = self.parse_type()?;
            self.expect(Tok::Gt, "'>' after prefix return type")?;
            if *self.peek() == Tok::Bullet
                || (*self.peek() == Tok::Lt && *self.peek_at(1) == Tok::Minus) {
                self.consume_return_first_marker()?;
                angle_separator = true;
            }
            Some(ty)
        } else if return_first {
            let ty = self.parse_type_with_return_marker(true)?;
            self.consume_return_first_marker()?;
            Some(ty)
        } else {
            None
        };
        let (name, pos) = self.ident("a function name")?;
        if *self.peek() == Tok::Lt {
            return Err(unsupported(self.pos(), "generic functions"));
        }
        self.expect(Tok::LParen, "'('")?;
        let params = self.parse_params(true)?;
        let ret = if let Some(ty) = prefix_type {
            if matches!(self.peek(), Tok::Arrow | Tok::Colon) {
                return Err(Diagnostic::new(self.pos(), "E_SYNTAX",
                    "callable with a prefix return type cannot declare a second result type"));
            }
            ty
        } else {
            self.parse_return_spec()?
        };
        if is_generator && ret != Type::GeneratorInt {
            return Err(Diagnostic::new(pos, "E_TYPE",
                "a 'fnc *gen' declaration must return Generator<int> in this frontend stage"));
        }
        self.in_generator = is_generator;
        let previous_stage = self.named_stage_allowed;
        self.named_stage_allowed = ordinary_fnc && !is_generator && prefix_type.is_none();
        let body = (|| -> R<Vec<Stmt>> {
            Ok(if return_first || (angle_type && (!named_keyword || angle_separator || explicit_mtd)) {
                self.parse_return_first_body()?
            } else if self.eat(&Tok::ColonColon) {
                // Compatibility slice: explicit parenthesized scalar expression
                // followed by end. Do not infer return from a statement block.
                if is_generator || ret != Type::Int {
                    return Err(unsupported(self.pos(), "non-int or generator :: expression body"));
                }
                let expression_pos = self.pos();
                self.expect(Tok::LParen, "'(' after '::'")?;
                let value = self.parse_expr()?;
                self.expect(Tok::RParen, "')' after expression body")?;
                self.expect_word("end")?;
                vec![Stmt::Return(Some(value), expression_pos)]
            } else {
                self.parse_block()?
            })
        })();
        self.named_stage_allowed = previous_stage;
        self.in_generator = false;
        let body = body?;
        let _ = start;
        Ok(Func {
            name,
            pos,
            is_generator,
            params,
            ret,
            body,
        })
    }

    fn parse_param(&mut self, allow_omittable: bool, attached: bool, slot: usize, defaults: &mut SlotDefaults) -> R<Param> {
        let pos = self.pos();
        if self.is_word("structural") {
            return Err(unsupported(pos, "structural parameters"));
        }
        // Contextual marker: a parameter or a nominal type named `rebind` stays legal.
        let rebind = self.is_word("rebind") && self.word_at(1).is_some()
            && !matches!(self.peek_at(2), Tok::Comma | Tok::RParen | Tok::Assign | Tok::Question);
        if rebind {
            self.advance();
            if self.is_word("rebind") && self.word_at(1).is_some() {
                return Err(Diagnostic::new(pos, "E_SYNTAX", "duplicate rebind marker"));
            }
            if self.is_word("mut") && self.word_at(1).is_some() {
                return Err(unsupported(pos, "rebind with writable referent access"));
            }
        }
        let exclusive = self.eat_word("mut");
        let name_first = matches!(self.peek(), Tok::Ident(_))
            && (*self.peek_at(1) == Tok::Colon
                || (*self.peek_at(1) == Tok::Question && *self.peek_at(2) == Tok::Colon));
        let (name, pos, ty, mutable, omittable, option) = if name_first {
            let (name, pos) = self.ident("a parameter name")?;
            let omittable = self.eat(&Tok::Question);
            self.expect(Tok::Colon, "':' after parameter name")?;
            let (ty, option) = self.attached_type(attached)?;
            let mutable = self.eat_word("mut");
            (name, pos, ty, mutable, omittable, option)
        } else {
            let (ty, option) = self.attached_type(attached)?;
            let mutable = self.eat_word("mut");
            let (name, pos) = self.ident("a parameter name")?;
            // A contiguous ?= or ?? starts a supplied-None clause.
            // The independent omission marker in x? ??= is a separate token.
            let clause = option && matches!(self.peek_at(1), Tok::Assign | Tok::Question)
                && self.toks.get(self.i + 1).is_some_and(|t|
                    t.pos.line == self.pos().line && t.pos.col == self.pos().col + 1);
            let omittable = !clause && self.eat(&Tok::Question);
            (name, pos, ty, mutable, omittable, option)
        };
        if exclusive && mutable {
            return Err(Diagnostic::new(pos, "E_SYNTAX", "duplicate mut formal"));
        }
        if rebind {
            if mutable || option || omittable || !matches!(ty, Type::Int | Type::Bool) {
                return Err(unsupported(pos, "rebind outside the copied scalar parameters"));
            }
            return self.finish_param(name, ty, true, false, false, allow_omittable, pos);
        }
        if option {
            if mutable || exclusive {
                return Err(unsupported(pos, "mutable Option argument"));
            }
            self.option_policy(ty, omittable, slot, defaults)?;
            return self.finish_param(name, ty, false, false, false, false, pos);
        }
        if attached && omittable {
            if mutable || exclusive || !matches!(ty, Type::Int | Type::Bool) {
                return Err(Diagnostic::new(pos, "E_OMITTABLE_DEFAULT", "default requires immutable scalar parameter"));
            }
            let start = self.pos();
            for (offset, token) in [Tok::Question, Tok::Question, Tok::Assign].into_iter().enumerate() {
                if self.pos().line != start.line || self.pos().col != start.col + offset as u32 {
                    return Err(self.expected("contiguous '??='"));
                }
                self.expect(token, "'??=' before literal default")?;
            }
            let at = self.pos();
            let negative = self.eat(&Tok::Minus);
            let kind = match (ty, self.peek()) {
                // Lexer reserves None for the magnitude of i64::MIN.
                (Type::Int, Tok::Int(n)) if negative => ExprKind::Unary(UnOp::Neg,
                    Box::new(Expr { kind: ExprKind::Int(*n), pos: self.pos() })),
                (Type::Int, Tok::Int(Some(n))) if *n <= i64::MAX as u64 => ExprKind::Int(Some(*n)),
                (Type::Bool, Tok::Ident(v)) if !negative && (v == "true" || v == "false") => ExprKind::Bool(v == "true"),
                _ => return Err(Diagnostic::new(at, "E_TYPE", "expected a matching scalar literal default")),
            };
            self.advance();
            defaults.values.insert(slot, Expr { kind, pos: at });
            // The value guest materializes omitted slots before the scalar ABI.
            return self.finish_param(name, ty, false, false, false, false, pos);
        }
        self.finish_param(name, ty, mutable || exclusive, exclusive, omittable, allow_omittable, pos)
    }

    fn finish_param(&self, name: String, ty: Type, mutable: bool, exclusive: bool,
        omittable: bool, allow_omittable: bool, pos: Pos) -> R<Param> {
        if ty == Type::Void {
            return Err(Diagnostic::new(pos, "E_TYPE", "a parameter cannot have type void"));
        }
        if *self.peek() == Tok::Assign {
            return Err(unsupported(self.pos(), "default parameter values"));
        }
        if omittable && (!allow_omittable || mutable || exclusive || !matches!(ty, Type::OptionInt | Type::OptionResultIntStr)) {
            return Err(Diagnostic::new(pos, "E_OMITTABLE_DEFAULT",
                "omission requires an immutable Option formal"));
        }
        Ok(Param { name, ty, mutable, exclusive, omittable, pos })
    }

    // ----------------------------------------------------------- statements

    fn parse_block(&mut self) -> R<Vec<Stmt>> {
        self.expect(Tok::LBrace, "'{'")?;
        self.enter()?;
        let mut out = Vec::new();
        while *self.peek() != Tok::RBrace {
            if *self.peek() == Tok::Eof {
                return Err(self.expected("'}'"));
            }
            self.parse_stmt_into(&mut out)?;
        }
        self.advance();
        self.leave();
        Ok(out)
    }

    fn parse_stmts_until(&mut self, stops: &[&str]) -> R<Vec<Stmt>> {
        self.enter()?;
        let mut out = Vec::new();
        loop {
            if let Some(w) = self.word_at(0) {
                if stops.contains(&w) {
                    break;
                }
            }
            if *self.peek() == Tok::Eof {
                let want: Vec<String> = stops.iter().map(|s| format!("'{s}'")).collect();
                return Err(self.expected(&want.join(" or ")));
            }
            if *self.peek() == Tok::RBrace {
                return Err(self.expected(&format!("'{}'", stops.last().unwrap())));
            }
            self.parse_stmt_into(&mut out)?;
        }
        self.leave();
        Ok(out)
    }

    fn parse_loop_body(&mut self) -> R<Vec<Stmt>> {
        if *self.peek() == Tok::LBrace {
            self.parse_block()
        } else if self.eat_word("do") {
            let body = self.parse_stmts_until(&["done"])?;
            self.expect_word("done")?;
            Ok(body)
        } else {
            Err(self.expected("'do' or '{'"))
        }
    }

    /// Java `Parser.consumeStatementTerminator`: a `;`, a safe statement
    /// boundary (`}` `fi` `end` `else` `elseif` `done` or end of input), or an
    /// implicit newline terminator (the next token starts on a later line).
    fn terminator(&mut self) -> R<()> {
        if self.eat(&Tok::Semi) {
            return Ok(());
        }
        let boundary = matches!(self.peek(), Tok::RBrace | Tok::Eof)
            || matches!(
                self.word_at(0),
                Some("fi" | "end" | "done" | "elif" | "elseif" | "else" | "catch" | "finally")
            );
        let newline = self.i > 0 && *self.peek() != Tok::Eof && self.toks[self.i - 1].pos.line < self.pos().line;
        if boundary || newline {
            Ok(())
        } else {
            Err(self.expected("';'"))
        }
    }

    // Closed scalar value matches use the same checked Match/Bind/Assign IR
    // as ordinary statements. The private result slot is inaccessible to
    // source names and every admitted arm has exactly one terminal write.
    // Deliberately excludes nested matches, cleanup and early control flow.
    fn parse_stmt_into(&mut self, out: &mut Vec<Stmt>) -> R<()> {
        let type_first = self.is_word("val")
            && self.word_at(1) == Some("int")
            && matches!(self.peek_at(2), Tok::Ident(_))
            && *self.peek_at(3) == Tok::Assign
            && self.word_at(4) == Some("match")
            && *self.peek_at(5) != Tok::Lt;
        let name_first = self.is_word("val")
            && matches!(self.peek_at(1), Tok::Ident(_))
            && *self.peek_at(2) == Tok::Colon
            && self.word_at(3) == Some("int")
            && *self.peek_at(4) == Tok::Assign
            && self.word_at(5) == Some("match")
            && *self.peek_at(6) != Tok::Lt;
        if !type_first && !name_first {
            out.push(self.parse_stmt()?);
            return Ok(());
        }
        let pos = self.pos();
        let slot = format!("\0closed_match_result_{}", self.i);
        self.expect_word("val")?;
        let name = if type_first {
            self.expect_word("int")?;
            self.ident("an int match result binding")?.0
        } else {
            let name = self.ident("an int match result binding")?.0;
            self.expect(Tok::Colon, "':' after match result binding")?;
            self.expect_word("int")?;
            name
        };
        self.expect(Tok::Assign, "'=' before value match")?;
        let mut lowered = self.parse_return_match(pos)?;
        let Stmt::Match { arms, .. } = &mut lowered else {
            return Err(unsupported(pos, "closed scalar value match requires direct checked arms"));
        };
        // This slice admits only unguarded bool partitions, exactly one
        // arm per value. No reliance on an initialized sentinel for coverage.
        let mut seen = [false; 2];
        for arm in arms.iter_mut() {
            let Pattern::Bool(value) = &arm.pattern else {
                return Err(unsupported(arm.pos, "closed scalar value match requires bool literal arms"));
            };
            let index = usize::from(*value);
            if arm.guard.is_some() || seen[index] {
                return Err(Diagnostic::new(arm.pos, "E_MATCH_VALUE",
                    "closed scalar value match requires disjoint unguarded arms"));
            }
            seen[index] = true;
            let Some(Stmt::Return(Some(value), ret_pos)) = arm.body.pop() else {
                return Err(Diagnostic::new(arm.pos, "E_MATCH_VALUE",
                    "closed scalar value match requires a terminal return"));
            };
            if !arm.body.iter().all(|stmt| matches!(stmt,
                Stmt::Bind { kind: BindKind::Val | BindKind::Const,
                    ty: Some(Type::Int), name, .. } if !name.starts_with('\0'))) {
                return Err(Diagnostic::new(arm.pos, "E_MATCH_VALUE",
                    "closed scalar match prefix requires explicitly typed fixed int bindings"));
            }
            arm.body.push(Stmt::Assign { name: slot.clone(), value, arrow: false, pos: ret_pos });
        }
        if seen != [true, true] {
            return Err(Diagnostic::new(pos, "E_MATCH_VALUE", "incomplete bool value match"));
        }
        out.push(Stmt::Bind { kind: BindKind::Let, name: slot.clone(), ty: Some(Type::Int),
            init: Expr { kind: ExprKind::Int(Some(0)), pos }, pos });
        out.push(lowered);
        out.push(Stmt::Bind { kind: BindKind::Val, name, ty: Some(Type::Int),
            init: Expr { kind: ExprKind::Var(slot), pos }, pos });
        Ok(())
    }

    fn parse_stmt(&mut self) -> R<Stmt> {
        let pos = self.pos();
        if self.lifecycle_start() {
            self.lifecycle_statement()?;
            return Err(unsupported(pos, "actor lifecycle execution"));
        }
        // The lexer retains single-character carets and questions for XOR
        // and postfix propagation. Only a contiguous statement marker is
        // coalesced here, including the six-character long spelling.
        let short = *self.peek() == Tok::Caret && self.toks.get(self.i + 1).is_some_and(|next| next.pos.line == self.pos().line && self.pos().col.checked_add(1) == Some(next.pos.col));
        let long = self.is_word("return") && self.toks.get(self.i + 1)
            .is_some_and(|next| next.pos.line == pos.line
                && pos.col.checked_add(6) == Some(next.pos.col));
        if (short || long) && *self.peek_at(1) == Tok::Question {
            self.advance();
            let explicit = *self.peek_at(1) == Tok::Assign && self.toks.get(self.i + 1).is_some_and(|next| next.pos.line == self.pos().line && self.pos().col.checked_add(1) == Some(next.pos.col));
            self.advance();
            if explicit { self.advance(); }
            return self.parse_conditional_return(pos, explicit);
        }
        if *self.peek() == Tok::At || (matches!(self.word_at(0), Some("int" | "bool" | "string" | "String")) && *self.peek_at(1) == Tok::At) {
            let s = self.parse_binding()?;
            self.terminator()?;
            return Ok(s);
        }
        if *self.peek() == Tok::LBrace || *self.peek() == Tok::LBracket {
            return Err(unsupported(pos, "destructuring"));
        }
        // Contiguous yield* is a dedicated token, not multiplication.
        if *self.peek() == Tok::YieldStar {
            if !self.in_generator {
                return Err(Diagnostic::new(pos, "E_YIELD",
                    "'yield*' is only valid inside a 'fnc *gen' generator"));
            }
            self.advance();
            let source = self.parse_expr()?;
            self.terminator()?;
            return Ok(Stmt::YieldFrom(source, pos));
        }
        // Statement-position '^' is the return alias. This frontend does not
        // yet lower expression-position XOR; keep that syntax distinct.
        let word = if *self.peek() == Tok::Caret {
            Some("return".to_owned())
        } else {
            self.word_at(0).map(str::to_owned)
        };
        match word.as_deref() {
            Some("val" | "const" | "let") => {
                let s = self.parse_binding()?;
                self.terminator()?;
                Ok(s)
            }
            // Java Parser.looksLikePrimitiveTypeFirstImmutableBinding: exactly
            // `int|bool|string|String name = expr` is an immutable binding.
            Some("int" | "bool" | "string" | "String")
                if matches!(self.peek_at(1), Tok::Ident(_)) && *self.peek_at(2) == Tok::Assign =>
            {
                let ty = self.parse_type()?;
                let (name, _) = self.ident("a variable name")?;
                self.advance();
                let init = self.parse_bare_root(false)?;
                self.terminator()?;
                Ok(Stmt::Bind {
                    kind: BindKind::Const,
                    name,
                    ty: Some(ty),
                    init,
                    pos,
                })
            }
            Some(_) if self.is_type_word(0) && matches!(self.peek_at(1), Tok::Ident(_)) => Err(Diagnostic::new(
                pos,
                "E_SYNTAX",
                "a local binding starts with 'val', 'const' or 'let' (for example 'val x: int = 1;'); only int, bool and string have the immutable 'T name = e' form",
            )),
            Some("yield") => {
                if !self.in_generator {
                    return Err(Diagnostic::new(pos, "E_YIELD",
                        "'yield' is only valid inside a 'fnc *gen' generator"));
                }
                self.advance();
                let value = self.parse_expr()?;
                self.terminator()?;
                Ok(Stmt::Yield(value, pos))
            }
            Some("return") => {
                self.advance();
                if self.is_word("match") || self.is_word("switch") {
                    if self.in_generator {
                        return Err(Diagnostic::new(pos, "E_RETURN",
                            "generator cannot return a match value"));
                    }
                    return self.parse_return_match(pos);
                }
                let at_end = matches!(self.peek(), Tok::Semi | Tok::RBrace)
                    || matches!(self.word_at(0), Some("fi" | "end" | "done" | "elif" | "elseif" | "else"));
                let explicit_void = self.is_word("void");
                if explicit_void { self.advance(); }
                let value = if at_end || explicit_void { None } else { Some(self.parse_bare_root(false)?) };
                if self.in_generator && value.is_some() {
                    return Err(Diagnostic::new(pos, "E_RETURN",
                        "generators may terminate with 'return;' but cannot return a value"));
                }
                self.terminator()?;
                Ok(Stmt::Return(value, pos))
            }
            Some("throw") => {
                self.advance();
                // Only the typed Error constructor is admitted by the
                // checker. A raw string is never silently throwable.
                let error = self.parse_expr()?;
                self.terminator()?;
                Ok(Stmt::Throw(error, pos))
            }
            // Contextual explicit assignment to an existing local. Reuse the
            // existing Stmt::Assign checker/lowering, including mutability,
            // type, move and scope checks; do not admit new lvalue forms here.
            // `set s.field <- value;` on the state loan of a handle_state guard.
            Some("set") if self.state_loan.is_some() && self.word_at(1) == self.state_loan.as_deref()
                && *self.peek_at(2) == Tok::Dot && matches!(self.peek_at(3), Tok::Ident(_))
                && *self.peek_at(4) == Tok::Lt && *self.peek_at(5) == Tok::Minus =>
            {
                self.advance();
                let (state, at) = self.ident("the state loan")?;
                self.advance();
                let (field, _) = self.ident("a state field")?;
                self.advance();
                self.advance();
                let value = self.parse_expr()?;
                self.terminator()?;
                Ok(Stmt::FieldAssign { target: Expr { kind: ExprKind::Var(state), pos: at }, field, value, pos })
            }
            Some("set") if self.set_arrow_ahead() => {
                let stmt = self.parse_set_arrow()?;
                self.terminator()?;
                Ok(stmt)
            }
            Some("set") if matches!(self.peek_at(1), Tok::Ident(_))
                && *self.peek_at(2) == Tok::Assign =>
            {
                self.advance();
                let stmt = self.parse_simple_assign()?;
                if *self.peek() == Tok::Assign {
                    return Err(unsupported(self.pos(), "chained assignment"));
                }
                self.terminator()?;
                Ok(stmt)
            }
            Some("guard") => self.parse_guard(),
            Some("if") => self.parse_if(false),
            Some("do") if self.word_at(1) == Some("if") => {
                self.advance();
                self.parse_if(true)
            }
            Some("while") => {
                self.advance();
                let cond = self.parse_cond_head()?;
                self.eat(&Tok::Semi);
                let body = self.parse_loop_body()?;
                Ok(Stmt::While { cond, body, pos })
            }
            Some("loop") => {
                self.advance();
                let body = self.parse_loop_body()?;
                Ok(Stmt::Loop { body, pos })
            }
            Some("for") => self.parse_for(),
            Some("block") => {
                self.advance();
                Ok(Stmt::Block(self.parse_block()?))
            }
            Some("break") => {
                self.advance();
                self.terminator()?;
                Ok(Stmt::Break(pos))
            }
            Some("continue") => {
                self.advance();
                self.terminator()?;
                Ok(Stmt::Continue(pos))
            }
            Some("match") => self.parse_match(false),
            Some("switch") => self.parse_scalar_colon_switch(false),
            Some("do") if self.word_at(1) == Some("switch") => {
                self.advance();
                self.parse_scalar_colon_switch(true)
            }
            Some("do") if self.word_at(1) == Some("sync") && self.word_at(2) == Some("task") => {
                // Check the explicit payload before parsing the body. A
                // nonvoid annotation is always E_TASK_RETURN_TYPE, even if
                // the body contains other unsupported effects.
                if *self.peek_at(3) == Tok::Lt && self.word_at(4) != Some("void") {
                    return Err(Diagnostic::new(pos, "E_TASK_RETURN_TYPE",
                        "do sync task accepts only void; use sync task<T> without do"));
                }
                self.advance();
                let expr = self.parse_expr()?;
                // In the "do" form the payload is void-only, including
                // when omitted and inferred. Never silently discard a value.
                match &expr.kind {
                    ExprKind::InlineTask { declared, result, .. }
                        if declared.is_none_or(|ty| ty == Type::Void) && result.is_none() => {}
                    _ => return Err(Diagnostic::new(pos, "E_TASK_RETURN_TYPE",
                        "do sync task requires void and must not return a value")),
                }
                self.terminator()?;
                Ok(Stmt::Expr(expr))
            }
            Some("do") if self.word_at(1) == Some("task") => {
                Err(unsupported(pos, "supervised task with cancellation/cleanup"))
            }
            Some("do") if self.word_at(1) == Some("match") => {
                self.advance();
                self.parse_match(true)
            }
            Some("do") if matches!(self.word_at(1), Some("select" | "nb")) => {
                Err(unsupported(pos, &format!("'do {}'", self.word_at(1).unwrap())))
            }
            Some("sync") if self.word_at(1) == Some("task") =>
                Err(Diagnostic::new(pos, "E_SYNTAX",
                    "standalone sync task requires 'do sync task'; use nonvoid tasks in a value context")),
            Some("trap") => {
                // Caller-side trap also works in expression-statement position.
                let e = self.parse_expr()?;
                self.terminator()?;
                Ok(Stmt::Expr(e))
            }
            // Only the bang spelling is the stop operation. Bare `stop` is a name.
            Some("stop") if *self.peek_at(1) == Tok::Bang =>
                Err(unsupported(pos, "'stop!'")),
            Some("stop") if matches!(self.peek_at(1), Tok::Ident(_)) && *self.peek_at(2) == Tok::Semi =>
                Err(Diagnostic::new(pos, "E_SYNTAX", "write 'stop!' to stop an actor; 'stop' is an ordinary name")),
            Some(w) if UNSUPPORTED_STMT.contains(&w) => Err(unsupported(pos, &format!("'{w}'"))),
            Some("fnc" | "routine") => Err(unsupported(pos, "nested functions")),
            _ => {
                let e = self.parse_bare_root(false)?;
                // Compound addition uses the existing checked binary addition.
                // Restrict it to locals: field/index targets need once-only lvalue lowering.
                if *self.peek() == Tok::PlusAssign {
                    let at = self.pos();
                    self.advance();
                    let value = self.parse_expr()?;
                    self.terminator()?;
                    return match e.kind {
                        ExprKind::Var(name) => Ok(Stmt::Assign {
                            name: name.clone(),
                            value: Expr {
                                kind: ExprKind::Binary(BinOp::Add, Box::new(Expr {
                                    kind: ExprKind::Var(name), pos,
                                }), Box::new(value)),
                                pos: at,
                            },
                            arrow: false,
                            pos,
                        }),
                        ExprKind::Member(target, field) if self.is_state_loan(&target) => Ok(Stmt::FieldAssign {
                            value: Expr {
                                kind: ExprKind::Binary(BinOp::Add, Box::new(Expr {
                                    kind: ExprKind::Member(target.clone(), field.clone()), pos,
                                }), Box::new(value)),
                                pos: at,
                            },
                            target: *target,
                            field,
                            pos,
                        }),
                        _ => Err(Diagnostic::new(at, "E_ASSIGN_TARGET",
                            "compound '+=' currently requires a mutable local variable")),
                    };
                }
                if *self.peek() == Tok::Assign {
                    let at = self.pos();
                    self.advance();
                    let value_of = |p: &mut Self| -> R<Expr> {
                        let value = p.parse_expr()?;
                        if *p.peek() == Tok::Assign {
                            return Err(unsupported(p.pos(), "chained assignment"));
                        }
                        p.terminator()?;
                        Ok(value)
                    };
                    return match e.kind {
                        ExprKind::Var(name) => {
                            let value = value_of(self)?;
                            Ok(Stmt::Assign { name, value, arrow: false, pos })
                        }
                        ExprKind::Member(target, field) => {
                            let value = value_of(self)?;
                            Ok(Stmt::FieldAssign {
                                target: *target,
                                field,
                                value,
                                pos,
                            })
                        }
                        _ => Err(Diagnostic::new(
                            at,
                            "E_ASSIGN_TARGET",
                            "only a local variable or a 'self' field can be assigned",
                        )),
                    };
                }
                if matches!(self.peek(), Tok::PlusPlus | Tok::MinusMinus) {
                    return Err(Diagnostic::new(
                        self.pos(),
                        "E_UNSUPPORTED",
                        "'++' and '--' exist only in a for update clause",
                    ));
                }
                if matches!(e.kind, ExprKind::InlineTask { .. }) {
                    return Err(Diagnostic::new(e.pos, "E_SYNTAX",
                        "standalone sync task requires 'do sync task'"));
                }
                self.terminator()?;
                Ok(Stmt::Expr(e))
            }
        }
    }

    /// grammar.ebnf `binding_decl`: `("val"|"const"|"let") (IDENT ":" type_ref | [type_ref] IDENT) "=" expression`.
    fn parse_binding(&mut self) -> R<Stmt> {
        let pos = self.pos();
        let prefix_ty = if matches!(self.word_at(0), Some("int" | "bool" | "string" | "String")) && *self.peek_at(1) == Tok::At {
            Some(self.parse_type()?)
        } else { None };
        let mut kind = if self.eat_word("val") { BindKind::Val }
        else if self.eat_word("const") || self.eat(&Tok::At) { BindKind::Const }
        else if self.eat_word("let") { BindKind::Let }
        else { return Err(self.expected("'val', 'const', '@' or 'let'")); };
        let explicit_mut = self.is_word("mut");
        if explicit_mut {
            if kind == BindKind::Val {
                self.warnings.push(Diagnostic::new(self.pos(), "redundant_mut", "'val' already implies mutable contents"));
            }
            self.advance();
            if kind == BindKind::Const { kind = BindKind::Val; }
        }
        // Only a direct spawn supplies the nominal type for a short
        // `const ActorRef a = spawn Worker() ...` declaration.
        let short_ref = kind == BindKind::Const && prefix_ty.is_none()
            && self.is_word("ActorRef") && matches!(self.peek_at(1), Tok::Ident(_))
            && *self.peek_at(2) == Tok::Assign && self.word_at(3) == Some("spawn");
        let (name, ty) = if short_ref {
            self.advance();
            let (name, _) = self.ident("an actor reference name")?;
            (name, None)
        } else if let Some(ty) = prefix_ty {
            let (name, _) = self.ident("a variable name")?;
            (name, Some(ty))
        } else if matches!(self.peek(), Tok::Ident(_)) && *self.peek_at(1) == Tok::Colon {
            let (name, _) = self.ident("a variable name")?;
            self.advance();
            (name, Some(self.parse_type()?))
        } else if matches!(self.peek(), Tok::Ident(_))
            && (matches!(self.peek_at(1), Tok::Ident(_))
                || (self.word_at(0).is_some_and(|w| self.scalar_owners.contains(w)) && *self.peek_at(1) == Tok::Lt)
                || (matches!(self.word_at(0), Some("Option" | "Result" | "ActorRef"))
                    && *self.peek_at(1) == Tok::Lt))
        {
            // Recognize generic type-first bindings without treating
            // 'Option' as a variable name and '<' as a comparison.
            let ty = self.parse_type()?;
            let (name, _) = self.ident("a variable name")?;
            (name, Some(ty))
        } else {
            let (name, _) = self.ident("a variable name")?;
            (name, None)
        };
        if ty == Some(Type::Void) {
            return Err(Diagnostic::new(pos, "E_TYPE", "a variable cannot have type void"));
        }
        if *self.peek() != Tok::Assign {
            return Err(Diagnostic::new(
                self.pos(),
                "E_UNINITIALIZED",
                format!("binding '{name}' needs an initializer"),
            ));
        }
        self.advance();
        let init = if self.struct_target && self.is_word("copy") && *self.peek_at(1) == Tok::Bang
            && matches!(self.peek_at(2), Tok::Ident(_)) && *self.peek_at(3) == Tok::Semi {
            let copy_pos = self.pos();
            let bang = self.toks[self.i + 1].pos;
            if bang.line != copy_pos.line || bang.col != copy_pos.col + 4 {
                return Err(Diagnostic::new(copy_pos, "E_SYNTAX", "copy! requires an adjacent bang"));
            }
            self.advance();
            self.advance();
            let (source, source_pos) = self.ident("a local scalar struct after copy!")?;
            Expr { kind: ExprKind::Call("$struct_copy_operand".to_owned(),
                vec![Expr { kind: ExprKind::Var(source), pos: source_pos }]), pos: copy_pos }
        } else {
            self.parse_bare_root(false)?
        };
        if short_ref && !matches!(init.kind, ExprKind::Spawn(..)) {
            return Err(Diagnostic::new(pos, "E_TYPE", "short ActorRef binding requires a direct spawn"));
        }
        if (kind == BindKind::Val || explicit_mut) && kind != BindKind::Const {
            if let Some(bindings) = self.struct_value_bindings.as_mut() {
                bindings.push(pos);
            }
        }
        Ok(Stmt::Bind { kind, name, ty, init, pos })
    }

    /// AttoLang dual-form early-exit guard. Both surface spellings lower
    /// through the same checked negated If statement. Unsupported payload
    /// narrowing remains checked elsewhere and must never be invented.
    fn parse_guard(&mut self) -> R<Stmt> {
        let pos = self.pos();
        self.expect_word("guard")?;
        let predicate = lazy_guard_predicate(self.parse_cond_head()?);
        let failure = if *self.peek() == Tok::LBrace {
            // An enclosing keyword if owns its following else/fi.
            // A stray else outside that context remains a syntax error.
            self.parse_block()?
        } else if self.eat_word("else") {
            let block = self.parse_stmts_until(&["end"])?;
            self.expect_word("end")?;
            block
        } else {
            return Err(Diagnostic::new(self.pos(), "E_GUARD",
                "guard requires '{ ... }' or 'else ... end' failure block"));
        };
        if guard_has_nonreturn_control_exit(&failure) || !guard_failure_returns(&failure) {
            return Err(Diagnostic::new(pos, "E_GUARD",
                "guard failure block must explicitly return on all reachable paths"));
        }
        Ok(Stmt::If {
            arms: vec![(
                Expr { kind: ExprKind::Unary(UnOp::Not, Box::new(predicate)), pos },
                failure,
            )],
            otherwise: None,
            pos,
        })
    }

    fn parse_if(&mut self, explicit_do: bool) -> R<Stmt> {
        let pos = self.pos();
        self.expect_word("if")?;
        let cond = self.parse_cond_head()?;
        let mut arms = Vec::new();
        let mut otherwise = None;
        let braced = *self.peek() == Tok::LBrace;
        if explicit_do && braced {
            return Err(self.expected("'then'"));
        }
        if braced {
            arms.push((cond, self.parse_block()?));
            loop {
                if self.eat_word("elif")
                    || self.eat_word("elseif")
                    || (self.is_word("else") && self.word_at(1) == Some("if") && {
                        self.advance();
                        self.advance();
                        true
                    })
                {
                    self.grow(1)?;
                    let c = self.parse_cond_head()?;
                    arms.push((c, self.parse_block()?));
                } else if self.is_word("else") && *self.peek_at(1) == Tok::LBrace {
                    // A keyword outer conditional may own a following non-braced else.
                    // A non-braced else may belong to an enclosing keyword if.
                    self.advance();
                    otherwise = Some(self.parse_block()?);
                    break;
                } else {
                    break;
                }
            }
        } else {
            self.eat(&Tok::Semi);
            if !(self.eat_word("then") || self.eat_word("do")) {
                return Err(self.expected("'then'"));
            }
            let stops = ["elif", "elseif", "else", "fi"];
            arms.push((cond, self.parse_stmts_until(&stops)?));
            loop {
                let is_elif = self.eat_word("elif")
                    || self.eat_word("elseif")
                    // In keyword form, only same-line `else if` is the
                    // legacy elif alias. A newline starts a nested if whose
                    // own fi must be consumed before the outer fi.
                    || (self.is_word("else") && self.word_at(1) == Some("if")
                        && self.toks.get(self.i + 1).is_some_and(|next| next.pos.line == self.pos().line) && {
                        self.advance();
                        self.advance();
                        true
                    });
                if is_elif {
                    self.grow(1)?;
                    let c = self.parse_cond_head()?;
                    self.eat(&Tok::Semi);
                    if !(self.eat_word("then") || self.eat_word("do")) {
                        return Err(self.expected("'then'"));
                    }
                    arms.push((c, self.parse_stmts_until(&stops)?));
                } else if self.eat_word("else") {
                    otherwise = Some(self.parse_stmts_until(&["fi"])?);
                    break;
                } else {
                    break;
                }
            }
        }
        // Braced statements own only their braces; a following fi may
        // close an enclosing keyword conditional and must not be consumed.
        if !braced && !self.eat_word("fi") {
            return Err(Diagnostic::new(
                self.pos(),
                if *self.peek() == Tok::Eof { "E_EOF" } else { "E_FI" },
                format!(
                    "expected 'fi' to close the if started at {}:{}, found {}",
                    pos.line,
                    pos.col,
                    describe(self.peek())
                ),
            ));
        }
        // each elif arm nests one level deeper in the lowered if/else chain
        self.height -= arms.len() as u32 - 1;
        Ok(Stmt::If { arms, otherwise, pos })
    }

    /// First executable profile: a typed scalar or already admitted
    /// Option/Result operand, and literal scalar approval selectors.
    fn parse_conditional_return(&mut self, pos: Pos, explicit: bool) -> R<Stmt> {
        if self.in_generator {
            return Err(Diagnostic::new(pos, "E_RETURN",
                "conditional value return is not allowed in a generator"));
        }
        let selectors = if explicit {
            let list = self.eat(&Tok::LBracket);
            let mut ints = Vec::new();
            let mut bools = Vec::new();
            loop {
                let at = self.pos();
                if ints.len() + bools.len() >= 64 {
                    return Err(Diagnostic::new(at, "E_SOURCE_LIMIT", "conditional return selector limit"));
                }
                if self.is_word("true") || self.is_word("false") {
                    let b = self.is_word("true");
                    self.advance();
                    if bools.contains(&b) {
                        return Err(Diagnostic::new(at, "E_MATCH", "duplicate conditional return selector"));
                    }
                    bools.push(b);
                } else {
                    let negative = self.eat(&Tok::Minus);
                    let value = match self.peek() {
                        Tok::Int(Some(v)) if negative => -(*v as i64),
                        Tok::Int(Some(v)) => *v as i64,
                        Tok::Int(None) if negative => i64::MIN,
                        Tok::Int(None) => return Err(Diagnostic::new(at, "E_INTEGER_RANGE", "conditional return selector out of range")),
                        _ => return Err(Diagnostic::new(at, "E_SYNTAX", "expected int or bool conditional return selector")),
                    };
                    self.advance();
                    if ints.contains(&value) {
                        return Err(Diagnostic::new(at, "E_MATCH", "duplicate conditional return selector"));
                    }
                    ints.push(value);
                }
                if !list || self.eat(&Tok::RBracket) { break; }
                self.expect(Tok::Comma, "',' between conditional return selectors")?;
            }
            Some((ints, bools))
        } else { None };
        if self.is_word("match") {
            return Err(unsupported(pos, "conditional return of value match requires typed value-match lowering"));
        }
        let subject = self.parse_expr()?;
        self.terminator()?;
        let binding = format!("\0conditional_return_{}", self.i);
        let value = Expr { kind: ExprKind::Var(binding.clone()), pos };
        self.grow(2)?;
        self.height -= 2;
        Ok(Stmt::Match { subject, pos, arms: vec![
            MatchArm { pattern: Pattern::Approval { binding, selectors },
                guard: None, body: vec![Stmt::Return(Some(value), pos)], pos },
            MatchArm { pattern: Pattern::Wild, guard: None, body: Vec::new(), pos },
        ] })
    }

    /// `pattern as [binding] [Type] name`: a whole-subject alias for copied scalars.
    /// No cast or ownership action; the checker verifies the actual subject type.
    fn parse_scalar_match_alias(&mut self, pattern: Pattern) -> R<Pattern> {
        if !self.eat_word("as") { return Ok(pattern); }
        let pos = self.pos();
        if !matches!(&pattern, Pattern::Wild | Pattern::Int(_) | Pattern::Bool(_)) {
            return Err(unsupported(pos, "non-scalar or compound match alias pattern"));
        }
        let mut rebind = self.is_word("rebind") && self.word_at(1).is_some_and(|w| w != "when");
        if rebind { self.advance(); }
        if self.is_word("mut") { return Err(unsupported(pos, "match alias referent mutation")); }
        if rebind && (self.is_word("const") || self.is_word("val") || self.is_word("let") ||
            (self.is_word("rebind") && self.word_at(1).is_some_and(|w| w != "when"))) {
            return Err(Diagnostic::new(pos, "E_SYNTAX", "duplicate or conflicting alias modifier"));
        }
        if self.eat_word("const") || self.eat_word("val") { /* fixed runtime alias */ }
        else if self.eat_word("let") { rebind = true; }
        if self.is_word("mut") { return Err(unsupported(pos, "match alias referent mutation")); }
        let ty = if self.word_at(1).is_some_and(|w| w != "when") || *self.peek_at(1) == Tok::Lt {
            Some(self.parse_type()?)
        } else { None };
        let (name, _) = self.ident("a match alias name")?;
        if name == "_" { return Err(unsupported(pos, "discard as a whole-subject alias")); }
        if self.is_word("as") { return Err(Diagnostic::new(self.pos(), "E_SYNTAX", "duplicate match alias")); }
        Ok(Pattern::Alias { inner: Box::new(pattern), name, ty, rebind })
    }

    /// A value-producing return-position match reuses the existing checked
    /// exhaustive Match lowering rather than creating a second evaluator.
    // Restricted lexical result proof for return-position lowering.
    // Reject unsupported CFG shapes rather than allowing a missing arm result
    // to become ordinary callable fallthrough. Ordinary procedural match
    // is unaffected. Typed checking still validates the result itself.
    fn return_match_arm_has_result(body: &[Stmt]) -> bool {
        let Some((last, prefix)) = body.split_last() else { return false; };
        // A preceding loop transfer or nested return must not bypass the
        // terminal result. Keep this first slice intentionally fail-closed.
        if !prefix.iter().all(|stmt| matches!(stmt,
            Stmt::Bind { .. } | Stmt::Assign { .. } | Stmt::FieldAssign { .. } | Stmt::Expr(_))) {
            return false;
        }
        match last {
            Stmt::Return(Some(_), _) => true,
            Stmt::Block(inner) => Self::return_match_arm_has_result(inner),
            Stmt::If { arms, otherwise: Some(other), .. } =>
                !arms.is_empty()
                    && arms.iter().all(|(_, branch)| Self::return_match_arm_has_result(branch))
                    && Self::return_match_arm_has_result(other),
            _ => false,
        }
    }

    // Restricted typed result paths, matching the Rust frontend profile.
    fn bind_typed_match_arm(body: &mut [Stmt], ty: Type, site: usize, next: &mut usize) -> bool {
        let Some((last, prefix)) = body.split_last_mut() else { return false; };
        if !prefix.iter().all(|stmt| matches!(stmt,
            Stmt::Bind { kind: BindKind::Val | BindKind::Const, .. })) {
            return false;
        }
        match last {
            Stmt::Return(Some(value), at) => {
                let pos = *at;
                let name = format!("\0braced_match_result_{site}_{}", *next);
                *next += 1;
                let init = value.clone();
                *last = Stmt::Block(vec![
                    Stmt::Bind { kind: BindKind::Val, name: name.clone(), ty: Some(ty), init, pos },
                    Stmt::Return(Some(Expr { kind: ExprKind::Var(name), pos }), pos),
                ]);
                true
            }
            Stmt::Block(inner) => Self::bind_typed_match_arm(inner, ty, site, next),
            Stmt::If { arms, otherwise: Some(other), .. } =>
                !arms.is_empty()
                    && arms.iter_mut().all(|(_, b)| Self::bind_typed_match_arm(b, ty, site, next))
                    && Self::bind_typed_match_arm(other, ty, site, next),
            _ => false,
        }
    }

    fn parse_return_match(&mut self, pos: Pos) -> R<Stmt> {
        let switch = self.eat_word("switch");
        if !switch { self.expect_word("match")?; }
        let result_type = if self.eat(&Tok::Lt) {
            let at = self.pos();
            let ty = self.parse_type()?;
            self.expect(Tok::Gt, "'>' after match result type")?;
            if !matches!(ty, Type::Int | Type::Bool | Type::Float | Type::Str) {
                return Err(unsupported(at, "typed match result outside primitive profile"));
            }
            Some(ty)
        } else { None };
        if switch && result_type.is_none() {
            return Err(unsupported(pos, "return switch requires an explicit primitive result type"));
        }
        let subject = self.parse_expr()?;
        self.expect_word("over")?;
        let mut arms = Vec::new();
        let mut named = false;
        let mut range_seen = false;
        let mut intervals = Vec::new();
        while !self.is_word("end") {
            if *self.peek() == Tok::Eof {
                return Err(Diagnostic::new(self.pos(), "E_EOF",
                    "expected 'end' to close return match"));
            }
            self.grow(1)?;
            let apos = self.pos();
            let mut interval = None;
            let pattern = if switch {
                if self.eat_word("default") {
                    Pattern::Wild
                } else {
                    self.expect_word("case")?;
                    let negative = self.eat(&Tok::Minus);
                    let pat = if negative {
                        let at = self.pos();
                        let value = match self.peek().clone() {
                            Tok::Int(Some(v)) => -(v as i64),
                            Tok::Int(None) => i64::MIN,
                            _ => return Err(unsupported(at, "negative switch label requires an integer literal")),
                        };
                        self.advance();
                        Pattern::Int(value)
                    } else {
                        // Do not admit a Pattern constant or a nominal variant
                        // through the general pattern parser.
                        let nominal = self.word_at(0).is_some()
                            && *self.peek_at(1) == Tok::Dot;
                        if !nominal && !matches!(self.peek(), Tok::Int(_))
                            && !matches!(self.word_at(0), Some("true" | "false")) {
                            return Err(unsupported(apos, "typed switch requires scalar literal or nominal variant cases or default"));
                        }
                        let parsed = self.parse_pattern()?;
                        if nominal && !matches!(parsed, Pattern::Variant(_, _)) {
                            return Err(unsupported(apos, "qualified switch case must be a nominal enum variant"));
                        }
                        parsed
                    };
                    if !matches!(pat, Pattern::Int(_) | Pattern::Bool(_) | Pattern::Variant(_, _)) {
                        return Err(unsupported(apos, "typed switch requires scalar literal cases or default"));
                    }
                    pat
                }
            } else if self.word_at(0).is_some_and(|n| self.named_pattern_enums.contains_key(n)) {
                if result_type.as_ref() != Some(&Type::Int) {
                    return Err(unsupported(apos, "named pattern requires typed int return match"));
                }
                named = true;
                let (lo, hi) = self.named_pattern_ref(true)?;
                interval = Some((lo, hi));
                if lo == hi && lo >= i64::MIN as i128 && hi <= i64::MAX as i128 { Pattern::Int(lo as i64) }
                else { range_seen = true; Pattern::Wild }
            } else if self.eat_word("in") {
                self.parse_int_membership()?
            } else if self.is_word("is") {
                self.parse_static_type_pattern()?
            } else if self.eat_word("on") {
                let pattern = self.parse_pattern()?;
                self.parse_scalar_match_alias(pattern)?
            } else {
                self.parse_direct_pattern_arm()?
            };
            let guard = if self.eat_word("when") {
                Some(self.parse_expr()?)
            } else {
                None
            };
            self.expect(Tok::Arrow, "'->' in a return match arm")?;
            let braced = *self.peek() == Tok::LBrace;
            let body = if braced {
                let mut body = self.parse_block()?;
                if let Some(ty) = result_type {
                    let mut next = 0;
                    if !Self::bind_typed_match_arm(&mut body, ty, self.i, &mut next) {
                        return Err(Diagnostic::new(apos, "E_RETURN",
                            "braced typed match arm must produce a value on every admitted normal path"));
                    }
                } else if !Self::return_match_arm_has_result(&body) {
                    return Err(Diagnostic::new(apos, "E_RETURN",
                        "braced return match arm must produce a value on every normal path"));
                }
                body
            } else {
                let value = self.parse_expr()?;
                if let Some(ty) = result_type {
                    // Compiler-private lexical binding enforces exact type;
                    // source identifiers cannot contain NUL.
                    let name = format!("\0match_result_{}", self.i);
                    vec![Stmt::Bind { kind: BindKind::Val, name: name.clone(), ty: Some(ty), init: value, pos: apos },
                         Stmt::Return(Some(Expr { kind: ExprKind::Var(name), pos: apos }), apos)]
                } else { vec![Stmt::Return(Some(value), apos)] }
            };
            intervals.push(interval);
            arms.push(MatchArm { pattern, guard, body, pos: apos });
            if braced {
                self.eat(&Tok::Comma);
            } else if !self.eat(&Tok::Comma) && !self.is_word("end") {
                return Err(Diagnostic::new(self.pos(), "E_SYNTAX",
                    "expected ',' between return match value arms"));
            }
        }
        self.expect_word("end")?;
        self.height -= arms.len() as u32;
        if arms.is_empty() {
            return Err(Diagnostic::new(pos, "E_SYNTAX",
                "return match requires at least one arm"));
        }
        if range_seen {
            self.terminator()?;
            return self.lower_named_range_match(subject, arms, intervals, pos);
        }
        if named {
            let mut values = std::collections::BTreeSet::new();
            let mut fallback = false;
            for (i, arm) in arms.iter().enumerate() {
                if arm.guard.is_some() { return Err(unsupported(arm.pos, "guarded named pattern")); }
                match &arm.pattern {
                    Pattern::Int(n) if values.insert(*n) => {},
                    Pattern::Int(_) => return Err(Diagnostic::new(arm.pos, "E_MATCH", "overlapping named pattern")),
                    Pattern::Wild if i + 1 == arms.len() => fallback = true,
                    _ => return Err(unsupported(arm.pos, "named pattern requires disjoint integer or final wildcard arms")),
                }
            }
            if !fallback { return Err(Diagnostic::new(pos, "E_MATCH", "non-exhaustive named pattern")); }
        }
        self.terminator()?;
        Ok(Stmt::Match { subject, arms, pos })
    }

    /// Java Parser.parseMatch. Canonical `match x over on P -> { } end`
    /// (or `over { on P { } }`); legacy `match [first] x [;] P -> { } end`
    /// with `else` as the catch-all. `do match` requires `over`.
    // Restricted imperative scalar switch. The checked Match IR already
    // retains one typed subject slot and one body per literal group. No guest
    // Pattern object or array is introduced. Require default in this slice.
    fn parse_scalar_colon_switch(&mut self, procedural: bool) -> R<Stmt> {
        let pos = self.pos();
        self.expect_word("switch")?;
        let subject = self.parse_expr()?;
        self.expect_word("over")?;
        let braced = self.eat(&Tok::LBrace);
        if !procedural && !braced {
            return Err(Diagnostic::new(pos, "E_SYNTAX",
                "imperative colon switch requires 'do switch' or 'switch over { ... }'"));
        }
        let mut arms = Vec::new();
        let mut seen = std::collections::BTreeSet::new();
        let mut fallback = false;
        loop {
            if (braced && *self.peek() == Tok::RBrace) || (!braced && self.is_word("end")) { break; }
            if *self.peek() == Tok::Eof { return Err(self.expected("switch closing delimiter")); }
            self.grow(1)?;
            let at = self.pos();
            if fallback { return Err(Diagnostic::new(at, "E_MATCH", "default must be the final switch arm")); }
            let mut guard = None;
            let pattern = if self.eat_word("default") {
                fallback = true;
                Pattern::Wild
            } else {
                self.expect_word("case")?;
                // A bare comparison is a predicate, never a bool value
                // label. Retain the checker-owned guard and source order.
                let offset = usize::from(*self.peek() == Tok::Minus);
                let literal_start = matches!(self.peek_at(offset), Tok::Int(_));
                let literal_group = literal_start && matches!(self.peek_at(offset + 1), Tok::Colon | Tok::Comma);
                if !literal_group {
                    let pred = self.parse_expr()?;
                    let simple = |e: &Expr| matches!(&e.kind, ExprKind::Int(Some(_)) | ExprKind::Var(_))
                        || matches!(&e.kind, ExprKind::Unary(UnOp::Neg, inner)
                            if matches!(&inner.kind, ExprKind::Int(_)));
                    if !matches!(&pred.kind, ExprKind::Binary(BinOp::Eq | BinOp::Ne | BinOp::Lt | BinOp::Le | BinOp::Gt | BinOp::Ge, lhs, rhs)
                        if simple(lhs) && simple(rhs)) {
                        return Err(unsupported(at, "switch predicate requires a comparison of scalar names or integer literals"));
                    }
                    if *self.peek() != Tok::Colon {
                        return Err(self.expected("':' after switch predicate (no mixed case lists)"));
                    }
                    guard = Some(pred);
                    Pattern::Wild
                } else {
                let mut labels = Vec::new();
                loop {
                    if labels.len() >= 64 || seen.len() >= 256 {
                        return Err(Diagnostic::new(at, "E_SOURCE_LIMIT", "scalar switch label limit"));
                    }
                    let label_pos = self.pos();
                    let negative = self.eat(&Tok::Minus);
                    let value = match self.peek().clone() {
                        Tok::Int(Some(v)) => if negative { -(v as i64) } else { v as i64 },
                        Tok::Int(None) if negative => i64::MIN,
                        Tok::Int(None) => return Err(Diagnostic::new(label_pos, "E_INTEGER_RANGE", "integer literal out of range")),
                        _ => return Err(unsupported(label_pos, "colon switch currently requires integer literal labels")),
                    };
                    self.advance();
                    if !seen.insert(value) {
                        return Err(Diagnostic::new(label_pos, "E_MATCH", "duplicate integer switch label"));
                    }
                    labels.push(value);
                    if !self.eat(&Tok::Comma) { break; }
                }
                Pattern::InInts(labels)
                }
            };
            self.expect(Tok::Colon, "':' after scalar switch label")?;
            self.enter()?;

            let body = (|| -> R<Vec<Stmt>> {
                let mut body = Vec::new();
                loop {
                    if self.is_word("case") || self.is_word("default")
                        || (braced && *self.peek() == Tok::RBrace)
                        || (!braced && self.is_word("end")) { break; }
                    if *self.peek() == Tok::Eof || *self.peek() == Tok::RBrace || self.is_word("end") {
                        return Err(self.expected("matching switch delimiter"));
                    }
                    self.parse_stmt_into(&mut body)?;
                }
                if body.is_empty() { return Err(self.expected("nonempty switch arm body")); }
                Ok(body)
            })();

            self.leave();
            arms.push(MatchArm { pattern, guard, body: body?, pos: at });
        }
        if braced { self.expect(Tok::RBrace, "'}' to close switch")?; }
        else { self.expect_word("end")?; }
        self.height -= arms.len() as u32;
        self.eat(&Tok::Semi);
        if seen.is_empty() || !fallback {
            return Err(Diagnostic::new(pos, "E_MATCH", "scalar switch requires at least one integer case and a final default in this profile"));
        }
        Ok(Stmt::Match { subject, arms, pos })
    }

    fn parse_match(&mut self, procedural: bool) -> R<Stmt> {
        let pos = self.pos();
        self.expect_word("match")?;
        if *self.peek() == Tok::Lt {
            return Err(unsupported(self.pos(), "value match ('match<T>')"));
        }
        self.eat_word("first");
        let subject = self.parse_expr()?;
        let over = self.eat_word("over");
        if !over {
            self.eat(&Tok::Semi);
        }
        let braced = over && self.eat(&Tok::LBrace);
        if procedural && !over {
            return Err(Diagnostic::new(
                self.pos(),
                "E_SYNTAX",
                "'do match' requires 'over' before its arms",
            ));
        }
        let mut arms = Vec::new();
        loop {
            let done = if braced { *self.peek() == Tok::RBrace } else { self.is_word("end") };
            if done || *self.peek() == Tok::Eof {
                break;
            }
            self.grow(1)?;
            let apos = self.pos();
            let membership = over && self.eat_word("in");
            let type_test = over && self.is_word("is");
            if over && !membership && !type_test && !self.eat_word("on") {
                let msg = if self.is_word("else") || self.is_word("default") {
                    "match has no default/else keyword; use 'on _ -> { ... }'"
                } else {
                    "every 'match ... over' arm must start with 'on', 'in', or 'is'"
                };
                return Err(Diagnostic::new(self.pos(), "E_SYNTAX", msg));
            }
            let pattern = if membership {
                self.parse_int_membership()?
            } else if !over && self.eat_word("else") {
                Pattern::Wild
            } else {
                let pattern = self.parse_pattern()?;
                if over { self.parse_scalar_match_alias(pattern)? } else { pattern }
            };
            let guard = if self.eat_word("when") { Some(self.parse_expr()?) } else { None };
            if *self.peek() == Tok::Assign && *self.peek_at(1) == Tok::Gt {
                return Err(Diagnostic::new(
                    self.pos(),
                    "E_SYNTAX",
                    "match implementations use the slim arrow '->'; '=>' is reserved for type definitions",
                ));
            }
            if !self.eat(&Tok::Arrow) && !braced {
                return Err(Diagnostic::new(self.pos(), "E_SYNTAX", "match arms in 'over ... end' use '->'"));
            }
            let body = self.parse_block()?;
            arms.push(MatchArm {
                pattern,
                guard,
                body,
                pos: apos,
            });
        }
        if braced {
            self.expect(Tok::RBrace, "'}' to close braced match")?;
        } else if !self.eat_word("end") {
            return Err(Diagnostic::new(
                self.pos(),
                if *self.peek() == Tok::Eof { "E_EOF" } else { "E_SYNTAX" },
                "expected 'end' to close match",
            ));
        }
        self.height -= arms.len() as u32;
        if arms.is_empty() {
            return Err(Diagnostic::new(pos, "E_SYNTAX", "match requires at least one arm"));
        }
        Ok(Stmt::Match { subject, arms, pos })
    }

    // Closed, file-prefix named equality patterns. No runtime enum or payload
    // allocation: references become the existing exact i64 Pattern::Int.
    // Prove a sorted disjoint contiguous frontier in i128. The runtime
    // subject is evaluated once, and every branch stays independently typed.
    // No new runtime pattern representation; reuse checked Bind/If/Return.
    fn lower_named_range_match(&mut self, subject: Expr, arms: Vec<MatchArm>, intervals: Vec<Option<(i128, i128)>>, pos: Pos) -> R<Stmt> {
        if arms.len() > 64 { return Err(unsupported(pos, "named range arm limit")); }
        let min = i64::MIN as i128;
        let max = i64::MAX as i128;
        let mut spans = Vec::new();
        let mut original = Vec::new();
        let mut fallback = false;
        for (i, (arm, interval)) in arms.iter().zip(intervals).enumerate() {
            if arm.guard.is_some() { return Err(unsupported(arm.pos, "guarded named range")); }
            let span = match (interval, &arm.pattern) {
                (Some(span), _) => Some(span),
                (None, Pattern::Int(n)) => Some((*n as i128, *n as i128)),
                (None, Pattern::Wild) if i + 1 == arms.len() => { fallback = true; None },
                _ => return Err(unsupported(arm.pos, "named range requires integer arms or final wildcard")),
            };
            if let Some((lo, hi)) = span {
                if lo < min || hi > max || lo > hi { return Err(Diagnostic::new(arm.pos, "E_MATCH", "unreachable empty named range")); }
                spans.push((lo, hi));
            }
            original.push(span);
        }
        spans.sort_unstable();
        let mut frontier = min;
        let mut gap = None;
        let mut previous = None;
        for (lo, hi) in spans {
            if previous.is_some_and(|p| lo <= p) { return Err(Diagnostic::new(pos, "E_MATCH", format!("overlapping named range at {lo}"))); }
            if gap.is_none() && lo > frontier { gap = Some(frontier); }
            frontier = hi + 1;
            previous = Some(hi);
        }
        if gap.is_none() && frontier <= max { gap = Some(frontier); }
        if !fallback {
            if let Some(g) = gap { return Err(Diagnostic::new(pos, "E_MATCH", format!("non-exhaustive named range; uncovered value {g}"))); }
        } else if gap.is_none() { return Err(Diagnostic::new(pos, "E_MATCH", "unreachable wildcard after complete named range coverage")); }
        let slot = format!("\0named_range_subject_{}", self.i);
        let literal = |n: i64| -> Expr {
            let magnitude = n.unsigned_abs();
            let inner = Expr { kind: ExprKind::Int(if magnitude == 1u64 << 63 { None } else { Some(magnitude) }), pos };
            if n < 0 { Expr { kind: ExprKind::Unary(UnOp::Neg, Box::new(inner)), pos } } else { inner }
        };
        let compare = |op, n| Expr { kind: ExprKind::Binary(op, Box::new(Expr { kind: ExprKind::Var(slot.clone()), pos }), Box::new(literal(n))), pos };
        let mut cases = Vec::new();
        let mut otherwise = None;
        let count = arms.len();
        for (i, (arm, span)) in arms.into_iter().zip(original).enumerate() {
            if i + 1 == count { otherwise = Some(arm.body); continue; }
            let (lo, hi) = span.expect("checked non-final interval");
            let cond = if lo == hi { compare(BinOp::Eq, lo as i64) } else {
                Expr { kind: ExprKind::Binary(BinOp::And, Box::new(compare(BinOp::Ge, lo as i64)), Box::new(compare(BinOp::Le, hi as i64))), pos }
            };
            cases.push((cond, arm.body));
        }
        let mut body = vec![Stmt::Bind { kind: BindKind::Val, name: slot, ty: Some(Type::Int), init: subject, pos }];
        if cases.is_empty() { body.extend(otherwise.unwrap_or_default()); }
        else { body.push(Stmt::If { arms: cases, otherwise, pos }); }
        Ok(Stmt::Block(body))
    }

    fn named_pattern_enum_ahead(&self) -> bool {
        self.word_at(0) == Some("define") && self.word_at(1) == Some("enum")
            && self.word_at(3) == Some("as") && self.word_at(4).is_some()
            && matches!(self.peek_at(5), Tok::Arrow | Tok::LParen)
    }

    fn named_pattern_i64(&mut self) -> R<i64> {
        let pos = self.pos();
        let neg = self.eat(&Tok::Minus);
        let n = match self.peek() {
            Tok::Int(Some(v)) => if neg { -(*v as i64) } else { *v as i64 },
            Tok::Int(None) if neg => i64::MIN,
            _ => return Err(Diagnostic::new(pos, "E_PATTERN_TYPE", "named pattern input requires an exact signed i64 literal")),
        };
        self.advance();
        Ok(n)
    }

    fn parse_named_pattern_enum(&mut self) -> R<()> {
        self.expect_word("define")?;
        self.expect_word("enum")?;
        let index = self.i;
        let (name, pos) = self.ident("a named pattern enum")?;
        if matches!(name.as_str(), "Pattern" | "Int" | "String" | "Option" | "Result" | "Some" | "None" | "Ok" | "Err" | "Integer" | "Symbol" | "f64" | "boolean")
            || self.pattern_constants.contains_key(&name) || self.pattern_type_aliases.contains_key(&name)
            || self.named_pattern_enums.contains_key(&name) {
            return Err(Diagnostic::new(pos, "E_PATTERN_NAME", "duplicate or reserved named pattern enum"));
        }
        if self.named_pattern_enums.len() >= 64 {
            return Err(Diagnostic::new(pos, "E_SOURCE_LIMIT", "named pattern enum limit"));
        }
        self.pattern_name_uses.insert(index);
        self.named_pattern_enums.insert(name.clone(), Default::default());
        self.expect_word("as")?;
        while !self.eat_word("end") {
            let (member, mpos) = self.ident("a named pattern member")?;
            let members = &self.named_pattern_enums[&name];
            if member == name || members.contains_key(&member) || members.len() >= 64 {
                return Err(Diagnostic::new(mpos, "E_PATTERN_NAME", "duplicate, reserved or excessive named pattern member"));
            }
            let mut params = Vec::new();
            if self.eat(&Tok::LParen) {
                loop {
                    self.expect_word("int")?;
                    let (param, ppos) = self.ident("a pattern parameter")?;
                    if param == name || param == member || params.contains(&param) || params.len() >= 2 {
                        return Err(Diagnostic::new(ppos, "E_PATTERN_NAME", "invalid, duplicate or excessive pattern parameter"));
                    }
                    params.push(param);
                    if !self.eat(&Tok::Comma) { break; }
                }
                self.expect(Tok::RParen, "')' after pattern parameters")?;
            }
            self.expect(Tok::Arrow, "'->' in named pattern declaration")?;
            let value = if !params.is_empty() {
                self.expect_word("on")?;
                if params.len() == 2 {
                    self.expect_word(&params[0])?;
                    self.expect(Tok::Dot, "first '.' in named range")?;
                    self.expect(Tok::Dot, "second '.' in named range")?;
                    self.expect_word(&params[1])?;
                    NamedPatternTemplate::Between
                } else {
                    let op = self.peek().clone();
                    let template = match op {
                        Tok::Lt => NamedPatternTemplate::Below,
                        Tok::Gt => NamedPatternTemplate::Above,
                        Tok::Le => NamedPatternTemplate::AtMost,
                        Tok::Ge => NamedPatternTemplate::AtLeast,
                        _ => NamedPatternTemplate::Exact,
                    };
                    if !matches!(template, NamedPatternTemplate::Exact) { self.advance(); }
                    self.expect_word(&params[0])?;
                    template
                }
            } else if self.eat_word("on") {
                let op = self.peek().clone();
                if matches!(op, Tok::Lt | Tok::Le | Tok::Gt | Tok::Ge) {
                    self.advance();
                    let n = self.named_pattern_i64()? as i128;
                    let (lo,hi) = match op {
                        Tok::Lt => (i64::MIN as i128, n - 1),
                        Tok::Le => (i64::MIN as i128, n),
                        Tok::Gt => (n + 1, i64::MAX as i128),
                        Tok::Ge => (n, i64::MAX as i128),
                        _ => unreachable!(),
                    };
                    NamedPatternTemplate::Closed(lo,hi)
                } else {
                    let n = self.named_pattern_i64()? as i128;
                    if self.eat(&Tok::Dot) {
                        self.expect(Tok::Dot, "second '.' in named range")?;
                        NamedPatternTemplate::Closed(n, self.named_pattern_i64()? as i128)
                    } else { NamedPatternTemplate::Closed(n, n) }
                }
            } else {
                let (lo,hi) = self.named_pattern_ref(false)?;
                NamedPatternTemplate::Closed(lo,hi)
            };
            self.named_pattern_enums.get_mut(&name).unwrap().insert(member, value);
            self.eat(&Tok::Semi);
        }
        Ok(())
    }

    fn named_pattern_ref(&mut self, allow_parameter: bool) -> R<(i128, i128)> {
        let pos = self.pos();
        let index = self.i;
        let (name, _) = self.ident("a named pattern enum")?;
        self.expect(Tok::Dot, "'.' before named pattern member")?;
        let (member, _) = self.ident("a named pattern member")?;
        let value = self.named_pattern_enums.get(&name).and_then(|m| m.get(&member)).copied()
            .ok_or_else(|| Diagnostic::new(pos, "E_PATTERN_NAME", "unknown or forward/cyclic named pattern member"))?;
        self.pattern_name_uses.insert(index);
        if let NamedPatternTemplate::Closed(lo,hi) = value {
            if *self.peek() == Tok::LParen {
                return Err(Diagnostic::new(pos, "E_PATTERN_TYPE", "closed pattern takes no arguments"));
            }
            Ok((lo,hi))
        } else {
            if !allow_parameter { return Err(unsupported(pos, "parameterized pattern alias")); }
            self.expect(Tok::LParen, "'(' before named pattern input")?;
            let n = self.named_pattern_i64()? as i128;
            let interval = match value {
                NamedPatternTemplate::Exact => (n,n),
                NamedPatternTemplate::Between => {
                    self.expect(Tok::Comma, "',' between named range inputs")?;
                    (n,self.named_pattern_i64()? as i128)
                },
                NamedPatternTemplate::Below => (i64::MIN as i128,n-1),
                NamedPatternTemplate::Above => (n+1,i64::MAX as i128),
                NamedPatternTemplate::AtMost => (i64::MIN as i128,n),
                NamedPatternTemplate::AtLeast => (n,i64::MAX as i128),
                NamedPatternTemplate::Closed(..) => unreachable!(),
            };
            self.expect(Tok::RParen, "')' after named pattern input")?;
            Ok(interval)
        }
    }

    fn parse_direct_pattern_arm(&mut self) -> R<Pattern> {
        let pos = self.pos();
        if matches!(self.word_at(0), Some("Some" | "None" | "Ok" | "Err")) {
            if self.word_at(0).is_some_and(|name| self.pattern_constants.contains_key(name)) {
                return Err(Diagnostic::new(pos, "E_PATTERN_NAME", "ambiguous stored Pattern and ADT constructor name"));
            }
            return self.parse_pattern();
        }
        if self.is_word("_") {
            self.advance();
            return Ok(Pattern::Wild);
        }
        if matches!(self.peek(), Tok::Ident(name) if self.pattern_constants.contains_key(name)) {
            if *self.peek_at(1) != Tok::LBracket {
                return self.pattern_ref(false);
            }
            let name_index = self.i;
            let (name, _) = self.ident("compile-time Pattern array name")?;
            self.expect(Tok::LBracket, "'[' in Pattern index")?;
            let index_pos = self.pos();
            let index = match self.peek() {
                Tok::Int(Some(n)) => usize::try_from(*n).map_err(|_| {
                    Diagnostic::new(index_pos, "E_PATTERN_INDEX", "Pattern index exceeds host index range")
                })?,
                _ => return Err(Diagnostic::new(index_pos, "E_PATTERN_INDEX",
                    "Pattern index must be a nonnegative integer literal")),
            };
            self.advance();
            self.expect(Tok::RBracket, "']' after Pattern index")?;
            let pattern = self.pattern_array_elements.get(&name)
                .ok_or_else(|| Diagnostic::new(pos, "E_PATTERN_TYPE", "index requires Pattern[]"))?
                .get(index).cloned()
                .ok_or_else(|| Diagnostic::new(index_pos, "E_PATTERN_INDEX", "Pattern index out of bounds"))?;
            self.pattern_name_uses.insert(name_index);
            return Ok(pattern);
        }
        Err(Diagnostic::new(pos, "E_SYNTAX",
            "expected 'on', 'in', 'is', '_' or a closed compile-time Pattern reference"))
    }

    fn pattern_ref(&mut self, array: bool) -> R<Pattern> {
        let pos = self.pos();
        let (name, _) = self.ident("compile-time pattern name")?;
        let (actual, pattern) = self.pattern_constants.get(&name).ok_or_else(||
            Diagnostic::new(pos, "E_PATTERN_NAME", "unknown or forward/cyclic Pattern reference"))?;
        if *actual != array {
            return Err(Diagnostic::new(pos, "E_PATTERN_TYPE", "Pattern and Pattern[] are distinct"));
        }
        self.pattern_name_uses.insert(self.i - 1);
        Ok(pattern.clone())
    }

    fn combine_patterns(parts: Vec<Pattern>, pos: Pos) -> R<Pattern> {
        let mut ints = Vec::new();
        let mut bools = Vec::new();
        let mut types = Vec::new();
        for part in parts {
            let (iv, bv, tv) = match part {
                Pattern::Int(v) => (vec![v], vec![], vec![]),
                Pattern::InInts(v) => (v, vec![], vec![]),
                Pattern::Bool(v) => (vec![], vec![v], vec![]),
                Pattern::StaticTypes(v) => (vec![], vec![], v),
                Pattern::ConstSet { ints, bools, types } => (ints, bools, types),
                _ => return Err(unsupported(pos, "stored binding or non-scalar pattern")),
            };
            for v in iv {
                if ints.contains(&v) { return Err(Diagnostic::new(pos, "E_MATCH", "duplicate pattern literal")); }
                ints.push(v);
            }
            for v in bv {
                if bools.contains(&v) { return Err(Diagnostic::new(pos, "E_MATCH", "duplicate boolean pattern")); }
                bools.push(v);
            }
            for v in tv {
                if types.contains(&v) { return Err(Diagnostic::new(pos, "E_MATCH", "duplicate canonical pattern type")); }
                types.push(v);
            }
            if ints.len() + bools.len() + types.len() > 64 {
                return Err(Diagnostic::new(pos, "E_SOURCE_LIMIT", "expanded Pattern set exceeds 64 alternatives"));
            }
        }
        if ints.is_empty() && bools.is_empty() && types.is_empty() {
            return Err(Diagnostic::new(pos, "E_MATCH", "empty Pattern set"));
        }
        Ok(Pattern::ConstSet { ints, bools, types })
    }

    fn parse_pattern_array(&mut self, depth: u32) -> R<Pattern> {
        let pos = self.pos();
        let parts = self.parse_pattern_array_elements(depth)?;
        Self::combine_patterns(parts, pos)
    }

    fn parse_pattern_array_elements(&mut self, depth: u32) -> R<Vec<Pattern>> {
        let pos = self.pos();
        if depth >= 32 { return Err(Diagnostic::new(pos, "E_SOURCE_LIMIT", "nested Pattern limit")); }
        self.expect(Tok::LBracket, "'[' in Pattern array")?;
        let mut parts = Vec::new();
        loop {
            if parts.len() >= 64 {
                return Err(Diagnostic::new(pos, "E_SOURCE_LIMIT", "Pattern array limit"));
            }
            parts.push(self.parse_pattern_descriptor(depth + 1)?);
            if self.eat(&Tok::RBracket) { break; }
            self.expect(Tok::Comma, "comma between patterns")?;
            if self.eat(&Tok::RBracket) { break; }
        }
        Ok(parts)
    }

    // Closed matcher equality union is a compile-time descriptor, not a closure allocation.
    fn parse_closed_matcher_pattern(&mut self, pos: Pos) -> R<Pattern> {
        self.expect(Tok::Pipe, "'|' before matcher parameter")?;
        let (name, _) = self.ident("a matcher parameter")?;
        if name == "_" || self.pattern_constants.contains_key(&name) || self.pattern_type_aliases.contains_key(&name) {
            return Err(Diagnostic::new(pos, "E_PATTERN_NAME", "reserved or shadowed matcher parameter"));
        }
        self.expect(Tok::Pipe, "'|' after matcher parameter")?;
        self.expect(Tok::Arrow, "'->' before matcher predicate")?;
        let mut parts = Vec::new();
        loop {
            if parts.len() >= 64 { return Err(Diagnostic::new(pos, "E_SOURCE_LIMIT", "matcher alternatives exceed 64")); }
            let (subject, at) = self.ident("matcher subject")?;
            if subject != name { return Err(Diagnostic::new(at, "E_PATTERN_NAME", "matcher must compare its own subject")); }
            if !self.eat_word("eq") && !self.eat(&Tok::EqEq) {
                return Err(Diagnostic::new(self.pos(), "E_SYNTAX", "matcher requires exact integer equality"));
            }
            let neg = self.eat(&Tok::Minus);
            let value = match self.peek() {
                Tok::Int(Some(v)) => if neg { -(*v as i64) } else { *v as i64 },
                Tok::Int(None) if neg => i64::MIN,
                _ => return Err(Diagnostic::new(self.pos(), "E_PATTERN_TYPE", "matcher requires signed i64 literal")),
            };
            self.advance();
            parts.push(Pattern::Int(value));
            if !self.adjacent_operator_pair(Tok::Pipe) { break; }
            self.advance(); self.advance();
        }
        Self::combine_patterns(parts, pos)
    }

    fn parse_pattern_descriptor(&mut self, depth: u32) -> R<Pattern> {
        let pos = self.pos();
        if depth >= 32 { return Err(Diagnostic::new(pos, "E_SOURCE_LIMIT", "nested Pattern limit")); }
        if self.eat_word("on") {
            if self.is_word("true") || self.is_word("false") {
                let b = self.is_word("true"); self.advance(); return Ok(Pattern::Bool(b));
            }
            if matches!(self.peek(), Tok::Ident(_)) { return self.pattern_ref(false); }
            let neg = self.eat(&Tok::Minus);
            let n = match self.peek() {
                Tok::Int(Some(v)) => if neg { -(*v as i64) } else { *v as i64 },
                Tok::Int(None) if neg => i64::MIN,
                _ => return Err(unsupported(pos, "stored pattern literal must be int or bool")),
            };
            self.advance(); return Ok(Pattern::Int(n));
        }
        if self.eat_word("match") { return self.parse_closed_matcher_pattern(pos); }
        if self.is_word("is") { return self.parse_static_type_pattern(); }
        if self.eat_word("in") {
            if *self.peek() == Tok::LBracket &&
                (matches!(self.word_at(1), Some("on" | "is" | "in")) ||
                 self.word_at(1).is_some_and(|name| self.pattern_constants.contains_key(name))) {
                return self.parse_pattern_array(depth + 1);
            }
            return self.parse_int_membership();
        }
        self.pattern_ref(false)
    }

    fn parse_pattern_constant(&mut self) -> R<()> {
        let pos = self.pos();
        self.expect_word("const")?;
        self.expect_word("Pattern")?;
        let array = self.eat(&Tok::LBracket);
        if array { self.expect(Tok::RBracket, "']' in Pattern[]")?; }
        let name_index = self.i;
        let (name, _) = self.ident("compile-time pattern name")?;
        if matches!(name.as_str(), "Pattern" | "Int" | "int" | "bool" | "boolean" | "float" | "f64" | "String" | "string") ||
            self.pattern_constants.contains_key(&name) || self.pattern_type_aliases.contains_key(&name) || self.named_pattern_enums.contains_key(&name) {
            return Err(Diagnostic::new(pos, "E_PATTERN_NAME", "duplicate or reserved Pattern name"));
        }
        if self.pattern_constants.len() >= 128 {
            return Err(Diagnostic::new(pos, "E_SOURCE_LIMIT", "too many Pattern declarations"));
        }
        self.expect(Tok::Assign, "'=' in Pattern declaration")?;
        let (pattern, elements) = if array {
            let elements = self.parse_pattern_array_elements(0)?;
            (Self::combine_patterns(elements.clone(), pos)?, Some(elements))
        } else {
            (self.parse_pattern_descriptor(0)?, None)
        };
        self.expect(Tok::Semi, "';' after Pattern declaration")?;
        self.pattern_name_uses.insert(name_index);
        if let Some(elements) = elements { self.pattern_array_elements.insert(name.clone(), elements); }
        self.pattern_constants.insert(name, (array, pattern));
        Ok(())
    }

    /// First membership slice: a bounded, nonempty literal int list.
    /// No dynamic collection expression or implicit runtime array allocation.
    fn parse_int_membership(&mut self) -> R<Pattern> {
        let pos = self.pos();
        if matches!(self.peek(), Tok::Ident(name) if self.pattern_constants.contains_key(name)) {
            return self.pattern_ref(true);
        }
        if *self.peek() == Tok::LBracket &&
            (matches!(self.word_at(1), Some("on" | "is" | "in")) ||
             self.word_at(1).is_some_and(|name| self.pattern_constants.contains_key(name))) {
            return self.parse_pattern_array(0);
        }
        if !self.eat(&Tok::LBracket) {
            return Err(unsupported(pos, "runtime collection membership arms"));
        }
        if self.eat(&Tok::RBracket) {
            return Err(Diagnostic::new(pos, "E_MATCH", "empty membership arm cannot match any value"));
        }
        let mut values = Vec::new();
        loop {
            if values.len() == 64 {
                return Err(Diagnostic::new(pos, "E_SOURCE_LIMIT", "membership arm exceeds 64 literal values"));
            }
            let at = self.pos();
            let negative = self.eat(&Tok::Minus);
            let value = match self.peek().clone() {
                Tok::Int(Some(v)) => if negative { -(v as i64) } else { v as i64 },
                Tok::Int(None) if negative => i64::MIN,
                Tok::Int(None) => return Err(Diagnostic::new(at, "E_INTEGER_RANGE", "integer literal out of range")),
                _ => return Err(unsupported(at, "nonliteral or noninteger membership element")),
            };
            self.advance();
            if values.contains(&value) {
                return Err(Diagnostic::new(at, "E_MATCH", "duplicate integer membership element"));
            }
            values.push(value);
            if self.eat(&Tok::RBracket) { break; }
            self.expect(Tok::Comma, "comma between membership values")?;
            if self.eat(&Tok::RBracket) { break; }
        }
        Ok(Pattern::InInts(values))
    }

    /// Static scalar type disjunction. The ordinary checker verifies the
    /// subject type and every reachable body before emitting any guest.
    fn parse_pattern_type_atom(&mut self) -> R<Vec<Type>> {
        let pos = self.pos();
        let spelling = match self.peek() {
            Tok::Ident(w) => w.clone(),
            _ => return Err(Diagnostic::new(pos, "E_SYNTAX", "expected a scalar pattern type")),
        };
        if let Some(types) = self.pattern_type_aliases.get(&spelling).cloned() {
            self.pattern_alias_uses.insert(self.i);
            self.advance();
            return Ok(types);
        }
        let ty = match spelling.as_str() {
            "int" | "Int" => Type::Int,
            "bool" | "boolean" => Type::Bool,
            "float" | "f64" => Type::Float,
            "string" | "String" => Type::Str,
            _ => return Err(unsupported(pos, "unknown, forward/cyclic or non-scalar pattern type")),
        };
        self.pattern_type_spellings.insert(spelling, pos);
        self.advance();
        Ok(vec![ty])
    }

    fn append_pattern_types(target: &mut Vec<Type>, alternatives: Vec<Type>, pos: Pos) -> R<()> {
        for ty in alternatives {
            if target.contains(&ty) {
                return Err(Diagnostic::new(pos, "E_MATCH", "duplicate canonical type in pattern type set"));
            }
            if target.len() >= 64 {
                return Err(Diagnostic::new(pos, "E_SOURCE_LIMIT", "pattern type expansion limit"));
            }
            target.push(ty);
        }
        Ok(())
    }

    fn parse_pattern_type_alias(&mut self) -> R<()> {
        let pos = self.pos();
        self.expect_word("type")?;
        let name_index = self.i;
        let (name, _) = self.ident("scalar pattern type alias")?;
        if matches!(name.as_str(), "Pattern" | "Int" | "int" | "bool" | "boolean" | "float" | "f64" | "String" | "string")
            || self.pattern_constants.contains_key(&name) || self.pattern_type_aliases.contains_key(&name) || self.named_pattern_enums.contains_key(&name) {
            return Err(Diagnostic::new(pos, "E_PATTERN_NAME", "duplicate or reserved scalar pattern type alias"));
        }
        if self.pattern_type_aliases.len() >= 128 {
            return Err(Diagnostic::new(pos, "E_SOURCE_LIMIT", "scalar pattern alias declaration limit"));
        }
        self.expect(Tok::Assign, "'=' in scalar pattern type alias")?;
        let mut types = Vec::new();
        loop {
            let next = self.parse_pattern_type_atom()?;
            Self::append_pattern_types(&mut types, next, pos)?;
            if !self.eat(&Tok::Pipe) { break; }
        }
        self.expect(Tok::Semi, "';' after scalar pattern type alias")?;
        self.pattern_alias_uses.insert(name_index);
        self.pattern_type_aliases.insert(name, types);
        Ok(())
    }

    fn parse_static_type_pattern(&mut self) -> R<Pattern> {
        let pos = self.pos();
        self.expect_word("is")?;
        let plural = self.eat_word("in");
        if plural && *self.peek() != Tok::LBracket {
            let pattern = self.pattern_ref(true)?;
            return match pattern {
                Pattern::ConstSet { ints, bools, types } if ints.is_empty() && bools.is_empty() =>
                    Ok(Pattern::StaticTypes(types)),
                _ => Err(Diagnostic::new(pos, "E_PATTERN_TYPE", "is in requires type-test-only Pattern[]")),
            };
        }
        if plural { self.expect(Tok::LBracket, "'[' in type list")?; }
        let mut types = Vec::new();
        loop {
            if *self.peek() == Tok::RBracket {
                return Err(Diagnostic::new(self.pos(), "E_SYNTAX", "type list must contain a type"));
            }
            let alternatives = self.parse_pattern_type_atom()?;
            Self::append_pattern_types(&mut types, alternatives, pos)?;
            if !plural || self.eat(&Tok::RBracket) { break; }
            self.expect(Tok::Comma, "comma between type alternatives")?;
        }
        if self.is_word("as") {
            return Err(unsupported(pos, "static type-list binding requires dedicated narrowing"));
        }
        Ok(Pattern::StaticTypes(types))
    }

    /// Java Parser.parsePattern, restricted to the forms this compiler lowers.
    fn parse_pattern(&mut self) -> R<Pattern> {
        let pos = self.pos();
        if matches!(self.peek(), Tok::Ident(name) if self.pattern_constants.contains_key(name)) {
            return self.pattern_ref(false);
        }
        match self.peek().clone() {
            Tok::Int(Some(v)) => {
                self.advance();
                Ok(Pattern::Int(v as i64))
            }
            Tok::Int(None) => Err(Diagnostic::new(
                pos,
                "E_INTEGER_RANGE",
                "integer literal does not fit in a signed 64-bit int",
            )),
            Tok::Float(_) => Err(unsupported(pos, "float literal patterns")),
            Tok::Str(_) => Err(unsupported(pos, "string literal patterns")),
            Tok::LParen => Err(unsupported(pos, "tuple patterns")),
            Tok::LBracket => Err(Diagnostic::new(
                pos,
                "E_SYNTAX",
                "list patterns are not supported; use tuples for fixed structural matching",
            )),
            Tok::Ident(w) => match w.as_str() {
                "true" | "false" => {
                    self.advance();
                    Ok(Pattern::Bool(w == "true"))
                }
                "None" => {
                    self.advance();
                    if *self.peek() == Tok::LParen {
                        return Err(Diagnostic::new(self.pos(), "E_ARITY",
                            "None is a zero-payload variant; write 'on None'"));
                    }
                    Ok(Pattern::Adt(w, None))
                }
                "Some" | "Ok" | "Err" => {
                    self.advance();
                    self.expect(Tok::LParen, "'(' after payload variant")?;
                    let bind = if self.eat(&Tok::RParen) { None }
                    else if self.eat_word("_") {
                        self.expect(Tok::RParen, "')' after ignored payload")?;
                        None
                    } else {
                        let (name, _) = self.ident("a payload binding or '_'")?;
                        self.expect(Tok::RParen, "')' after payload binding")?;
                        Some(name)
                    };
                    Ok(Pattern::Adt(w, bind))
                },
                "_" => {
                    self.advance();
                    Ok(Pattern::Wild)
                }
                "is" => self.parse_static_type_pattern(),
                "structural" => Err(unsupported(pos, "structural type patterns")),
                _ => {
                    self.advance();
                    if *self.peek() == Tok::Dot {
                        self.advance();
                        let (variant, _) = self.ident("an enum variant")?;
                        if self.is_word("as") || *self.peek() == Tok::Dot {
                            return Err(unsupported(self.pos(), "variant payload patterns"));
                        }
                        return Ok(Pattern::Variant(w, variant));
                    }
                    if *self.peek() == Tok::LParen {
                        return Err(unsupported(pos, "constructor patterns"));
                    }
                    if let Tok::Ident(next) = self.peek() {
                        if next != "when" && next != "_" {
                            return Err(unsupported(pos, "typed binding patterns ('Type name')"));
                        }
                        // A binding followed by 'when' is a guarded
                        // binder, not a typed pattern. parse_match and
                        // parse_return_match will read the guard in the arm
                        // scope, after the bound name is introduced.
                    }
                    if w.chars().next().is_some_and(|c| c.is_uppercase()) {
                        return Err(unsupported(pos, "constructor patterns"));
                    }
                    if is_reserved(&w) {
                        return Err(Diagnostic::new(pos, "E_RESERVED", format!("'{w}' is a reserved word")));
                    }
                    Ok(Pattern::Bind(w))
                }
            },
            _ => Err(Diagnostic::new(pos, "E_SYNTAX", "expected match pattern")),
        }
    }

    fn parse_for(&mut self) -> R<Stmt> {
        let pos = self.pos();
        self.expect_word("for")?;
        if matches!(self.peek(), Tok::Ident(_)) && self.word_at(1) == Some("in") {
            let (name, _) = self.ident("an iteration variable")?;
            self.expect_word("in")?;
            let source = self.parse_expr()?;
            let body = self.parse_loop_body()?;
            return Ok(Stmt::ForIn { name, source, body, pos });
        }
        let paren = self.eat(&Tok::LParen);
        if matches!(self.word_at(0), Some("const" | "let")) && self.word_at(2) == Some("of") {
            return Err(unsupported(self.pos(), "'for ... of' loops"));
        }
        let init = if *self.peek() == Tok::Semi {
            None
        } else if matches!(self.word_at(0), Some("val" | "const" | "let")) {
            Some(Box::new(self.parse_binding()?))
        } else if self.is_type_word(0) && matches!(self.peek_at(1), Tok::Ident(_)) {
            // grammar.ebnf for_init: type_ref IDENT "=" expression (immutable loop variable is useless; treat as let)
            let pos = self.pos();
            let ty = self.parse_type()?;
            let (name, _) = self.ident("a loop variable")?;
            self.expect(Tok::Assign, "'='")?;
            let init = self.parse_expr()?;
            Some(Box::new(Stmt::Bind {
                kind: BindKind::Let,
                name,
                ty: Some(ty),
                init,
                pos,
            }))
        } else {
            Some(Box::new(self.parse_simple_assign()?))
        };
        self.expect(Tok::Semi, "';'")?;
        let cond = if *self.peek() == Tok::Semi {
            None
        } else {
            Some(self.parse_cond()?)
        };
        self.expect(Tok::Semi, "';'")?;
        let update_end = if paren { Tok::RParen } else { Tok::LBrace };
        let update = if *self.peek() == update_end || (!paren && self.is_word("do")) {
            None
        } else {
            let upos = self.pos();
            if self.is_word("set") && self.set_arrow_ahead() {
                Some(Box::new(self.parse_set_arrow()?))
            } else {
                let (name, _) = self.ident("a loop variable")?;
                if self.eat(&Tok::PlusPlus) {
                    Some(Box::new(incr(name, upos, BinOp::Add)))
                } else if self.eat(&Tok::MinusMinus) {
                    Some(Box::new(incr(name, upos, BinOp::Sub)))
                } else {
                    self.expect(Tok::Assign, "'++', '--' or '='")?;
                    let value = self.parse_expr()?;
                    Some(Box::new(Stmt::Assign { name, value, arrow: false, pos: upos }))
                }
            }
        };
        if paren {
            self.expect(Tok::RParen, "')'")?;
        }
        let body = self.parse_loop_body()?;
        Ok(Stmt::For {
            init,
            cond,
            update,
            body,
            pos,
        })
    }

    /// `set NAME <-`, with the two arrow tokens touching. The caller has
    /// already matched `set`; `< -` stays a comparison with a negation.
    fn set_arrow_ahead(&self) -> bool {
        matches!(self.peek_at(1), Tok::Ident(_))
            && *self.peek_at(2) == Tok::Lt
            && *self.peek_at(3) == Tok::Minus
            && self.toks.get(self.i + 2).zip(self.toks.get(self.i + 3)).is_some_and(|(a, b)| {
                a.pos.line == b.pos.line && a.pos.col.checked_add(1) == Some(b.pos.col)
            })
    }

    fn parse_set_arrow(&mut self) -> R<Stmt> {
        let pos = self.pos();
        self.expect_word("set")?;
        let (name, _) = self.ident("a local variable name")?;
        self.expect(Tok::Lt, "'<'")?;
        self.expect(Tok::Minus, "'-'")?;
        let value = self.parse_expr()?;
        Ok(Stmt::Assign { name, value, arrow: true, pos })
    }

    fn parse_simple_assign(&mut self) -> R<Stmt> {
        let pos = self.pos();
        let (name, _) = self.ident("a variable name")?;
        self.expect(Tok::Assign, "'='")?;
        let value = self.parse_expr()?;
        Ok(Stmt::Assign { name, value, arrow: false, pos })
    }

    // ---------------------------------------------------------- expressions

    fn parse_cond_head(&mut self) -> R<Expr> {
        let c = self.parse_cond()?;
        if *self.peek() == Tok::Assign {
            return Err(Diagnostic::new(
                self.pos(),
                "E_ASSIGN_CONDITION",
                "assignment is not allowed in a condition; use 'eq' to compare",
            ));
        }
        if self.is_word("as") {
            return Err(unsupported(self.pos(), "conditional 'as let' bindings"));
        }
        Ok(c)
    }

    /// `condition = condition_and { "|" condition_and } ;
    ///  condition_and = equality { "," equality } ;`
    fn parse_cond(&mut self) -> R<Expr> {
        self.cond += 1;
        let r = (|| {
            let mut links = 0;
            let mut left = self.parse_cond_and()?;
            while *self.peek() == Tok::Pipe {
                let pos = self.pos();
                self.advance();
                self.grow(1)?;
                links += 1;
                let right = self.parse_cond_and()?;
                left = Expr {
                    kind: ExprKind::Binary(BinOp::Or, Box::new(left), Box::new(right)),
                    pos,
                };
            }
            self.height -= links;
            Ok(left)
        })();
        self.cond -= 1;
        r
    }

    fn parse_cond_and(&mut self) -> R<Expr> {
        let mut links = 0;
        let mut left = self.parse_logical_or()?;
        while *self.peek() == Tok::Comma {
            let pos = self.pos();
            self.advance();
            self.grow(1)?;
            links += 1;
            let right = self.parse_logical_or()?;
            left = Expr {
                kind: ExprKind::Binary(BinOp::And, Box::new(left), Box::new(right)),
                pos,
            };
        }
        self.height -= links;
        Ok(left)
    }

    pub fn parse_expr(&mut self) -> R<Expr> {
        self.enter()?;
        let saved = self.cond;
        self.cond = 0;
        let r = self.parse_ternary();
        self.cond = saved;
        self.leave();
        r
    }

    /// Short-circuit logical operators are distinct from comma/pipe condition
    /// operators, which are eagerly evaluated. The lexer deliberately keeps
    /// paired pipes as two tokens: initial || still starts a zero-arg lambda.
    /// In infix position only, a pair is logical OR.
    fn adjacent_operator_pair(&self, token: Tok) -> bool {
        let Some(next) = self.toks.get(self.i + 1) else { return false; };
        let current = &self.toks[self.i];
        current.tok == token && next.tok == token
            && current.pos.line == next.pos.line
            && current.pos.col.checked_add(1) == Some(next.pos.col)
    }

    fn parse_logical_or(&mut self) -> R<Expr> {
        let mut left = self.parse_logical_and()?;
        let mut links = 0;
        while self.adjacent_operator_pair(Tok::Pipe) {
            let pos = self.pos();
            self.advance();
            self.advance();
            self.grow(1)?;
            links += 1;
            let right = self.parse_logical_and()?;
            left = Expr {
                kind: ExprKind::Ternary(
                    Box::new(left),
                    Box::new(Expr { kind: ExprKind::Bool(true), pos }),
                    Box::new(right),
                ),
                pos,
            };
        }
        self.height -= links;
        Ok(left)
    }

    /// a && b lowers to a ? b : false. The normal typed ternary emitter
    /// evaluates a exactly once and b only when a is true. No eager builtin
    /// and no changed meaning for unary & (reserved ownership/borrow form).
    fn parse_logical_and(&mut self) -> R<Expr> {
        let mut left = self.parse_equality()?;
        let mut links = 0;
        while self.adjacent_operator_pair(Tok::Amp) {
            let pos = self.pos();
            if self.struct_target {
                let next = self.toks[(self.i + 1).min(self.toks.len() - 1)].pos;
                if pos.line != next.line || pos.col.checked_add(1) != Some(next.col) {
                    return Err(Diagnostic::new(pos, "E_SYNTAX", "'&&' must be contiguous"));
                }
            }
            self.advance();
            self.advance();
            self.grow(1)?;
            links += 1;
            let right = self.parse_equality()?;
            left = Expr {
                kind: ExprKind::Ternary(
                    Box::new(left),
                    Box::new(right),
                    Box::new(Expr { kind: ExprKind::Bool(false), pos }),
                ),
                pos,
            };
        }
        self.height -= links;
        Ok(left)
    }

    /// The current stage lowering does not participate in the token-based
    /// routine, module, generic or callback passes. Reject mixed profiles
    /// before any of those passes can rewrite the lexical self-name.
    pub(crate) fn check_named_stage_profile(tokens: &[Token]) -> R<()> {
        let stage = tokens.windows(2).find(|w| w[0].tok == Tok::PipeGt
            && matches!(&w[1].tok, Tok::Ident(n) if n == "fnc"));
        let Some(stage) = stage else { return Ok(()); };
        if tokens.iter().any(|t| matches!(&t.tok, Tok::Ident(n)
            if matches!(n.as_str(), "routine" | "Fnc" | "module" | "namespace"
                | "import" | "class" | "actor" | "struct" | "enum" | "type"
                | "declare" | "export" | "extern" | "gen" | "generator" | "suspends" | "mtd")))
            || tokens.windows(3).any(|w| matches!(&w[0].tok, Tok::Ident(n) if n == "fnc")
                && matches!(&w[1].tok, Tok::Ident(_)) && w[2].tok == Tok::Lt)
        {
            return Err(unsupported(stage[0].pos,
                "named pipeline stages require flat ordinary functions without mixed lowering profiles"));
        }
        Ok(())
    }

    /// Initial direct AOT slice: an explicitly typed unary int function,
    /// one return expression or exhaustive scalar return-match, no captures,
    /// no arbitrary calls, and no escaping callable value. Reuse ordinary
    /// function checking and Wasm recursive-call quota, not a host evaluator.
    fn parse_closed_named_stage(&mut self) -> R<String> {
        let pos = self.pos();
        if !self.named_stage_allowed || self.in_generator || self.struct_target || self.struct_value_bindings.is_some() {
            return Err(unsupported(pos, "nested or non-function named pipeline stage"));
        }
        if self.named_stage_helpers.len() >= 64 {
            return Err(Diagnostic::new(pos, "E_SOURCE_LIMIT", "too many named pipeline stages"));
        }
        self.expect_word("fnc")?;
        let (name, _) = self.ident("a named pipeline callable")?;
        self.expect(Tok::LParen, "'(' after named stage")?;
        let params = self.parse_params(true)?;
        if params.len() != 1 || params[0].ty != Type::Int || params[0].mutable {
            return Err(unsupported(pos, "named stage requires one immutable int parameter"));
        }
        if params[0].name == name {
            return Err(Diagnostic::new(pos, "E_DUPLICATE", "parameter duplicates recursive self-name"));
        }
        if !(self.eat(&Tok::Colon) || self.eat(&Tok::Arrow)) {
            return Err(Diagnostic::new(self.pos(), "E_RETURN_ANNOTATION", "named stage requires an explicit result type"));
        }
        self.expect_word("int")?;
        let hidden = format!("$named_stage_{}", self.named_stage_helpers.len());
        // Disable recursive parsing of this special stage production in its
        // own body; only its ordinary lexical self-call is admitted.
        let previous = self.named_stage_allowed;
        self.named_stage_allowed = false;
        let parsed = (|| -> R<Stmt> {
            self.expect(Tok::LBrace, "'{' after named stage result type")?;
            if !self.eat_word("return") && !self.eat(&Tok::Caret) {
                return Err(self.expected("return or '^' in named stage"));
            }
            let statement = if self.is_word("match") {
                self.parse_return_match(pos)?
            } else {
                let value = self.parse_expr()?;
                self.terminator()?;
                Stmt::Return(Some(value), pos)
            };
            self.expect(Tok::RBrace, "'}' after named stage return")?;
            Ok(statement)
        })();
        self.named_stage_allowed = previous;
        let mut body = parsed?;
        let param = params[0].name.as_str();
        // Prove the entire accepted body is closed BEFORE hoisting.
        // Free variables and other calls may not fall through to globals
        // with the same spelling; the ordinary typed checker then checks
        // arithmetic, return types, arity, match patterns and exhaustiveness.
        fn closed(e: &mut Expr, param: &str, name: &str, hidden: &str, depth: usize) -> R<()> {
            if depth >= 128 {
                return Err(Diagnostic::new(e.pos, "E_NESTING", "named stage expression nesting limit"));
            }
            match &mut e.kind {
                ExprKind::Int(_) => Ok(()),
                ExprKind::Var(n) if n == param => Ok(()),
                ExprKind::Unary(UnOp::Neg | UnOp::Plus, inner) =>
                    closed(inner, param, name, hidden, depth + 1),
                ExprKind::Binary(BinOp::Add | BinOp::Sub | BinOp::Mul | BinOp::Div | BinOp::DivTrunc, left, right) => {
                    closed(left, param, name, hidden, depth + 1)?;
                    closed(right, param, name, hidden, depth + 1)
                }
                ExprKind::Call(target, args) if target == name => {
                    if args.len() != 1 {
                        return Err(Diagnostic::new(e.pos, "E_ARITY", "recursive named stage requires one argument"));
                    }
                    closed(&mut args[0], param, name, hidden, depth + 1)?;
                    *target = hidden.to_owned();
                    Ok(())
                }
                _ => Err(Diagnostic::new(e.pos, "E_UNSUPPORTED",
                    "named stage admits only closed integer expressions and direct self-calls")),
            }
        }
        match &mut body {
            Stmt::Return(Some(value), _) => closed(value, param, &name, &hidden, 0)?,
            Stmt::Match { subject, arms, .. } => {
                closed(subject, param, &name, &hidden, 0)?;
                for arm in arms {
                    if !matches!(&arm.pattern, Pattern::Int(_) | Pattern::Wild) || arm.guard.is_some() {
                        return Err(unsupported(arm.pos, "named stage scalar match pattern or guard"));
                    }
                    match arm.body.as_mut_slice() {
                        [Stmt::Return(Some(value), _)] => closed(value, param, &name, &hidden, 0)?,
                        _ => return Err(unsupported(arm.pos, "named stage match arm body")),
                    }
                }
            }
            _ => return Err(unsupported(pos, "named stage body")),
        }
        self.named_stage_helpers.push(Func {
            name: hidden.clone(), pos, is_generator: false,
            params, ret: Type::Int, body: vec![body],
        });
        Ok(hidden)
    }

    fn parse_ternary(&mut self) -> R<Expr> {
        let mut c = self.parse_logical_or()?;
        // Functional pipeline: value |> f |> g(extra) lowers to g(f(value), extra).
        // Only ordinary named functions are admitted: no computed callees,
        // receiver calls or actor piping. This preserves argument evaluation
        // order and leaves arity/type checking to the existing call checker.
        let mut links = 0;
        while *self.peek() == Tok::PipeGt {
            let pos = self.pos();
            self.advance();
            if self.is_word("fnc") {
                let name = self.parse_closed_named_stage()?;
                self.grow(1)?;
                links += 1;
                c = Expr { kind: ExprKind::Call(name, vec![c]), pos };
                continue;
            }
            let stage = self.parse_postfix()?;
            let (name, mut args) = match stage.kind {
                ExprKind::Var(name) => (name, Vec::new()),
                ExprKind::Call(name, args) => (name, args),
                _ => return Err(unsupported(pos, "pipeline stages other than named function calls")),
            };
            if args.len() >= MAX_PARAMS {
                return Err(Diagnostic::new(pos, "E_SOURCE_LIMIT", "pipeline exceeds the call argument limit"));
            }
            self.grow(1)?;
            links += 1;
            args.insert(0, c);
            c = Expr { kind: ExprKind::Call(name, args), pos };
        }
        self.height -= links;
        // Right associative: f <| g <| x is f(g(x)); retain existing
        // checked call/type/overflow semantics. Mixed bare |> / <| is
        // deliberately rejected instead of silently reordering effects.
        if *self.peek() == Tok::PipeLt {
            let pos = self.pos();
            if links != 0 {
                return Err(Diagnostic::new(pos, "E_PIPE_DIRECTION",
                    "mixing '|>' and '<|' without parentheses is ambiguous"));
            }
            let (name, mut args) = match c.kind {
                ExprKind::Var(name) => (name, Vec::new()),
                ExprKind::Call(name, args) => (name, args),
                _ => return Err(unsupported(pos, "reverse-pipeline callee other than a named function")),
            };
            if args.len() >= MAX_PARAMS {
                return Err(Diagnostic::new(pos, "E_SOURCE_LIMIT", "pipeline exceeds call argument limit"));
            }
            self.advance();
            let rhs_start = self.i;
            self.enter()?;
            let argument = self.parse_ternary();
            self.leave();
            let argument = argument?;
            // A reverse right operand may contain a grouped forward pipe,
            // but an unparenthesized mixed chain has no defined ordering.
            let mut group_depth = 0usize;
            for token in &self.toks[rhs_start..self.i] {
                match &token.tok {
                    Tok::LParen | Tok::LBracket | Tok::LBrace => group_depth += 1,
                    Tok::RParen | Tok::RBracket | Tok::RBrace => {
                        group_depth = group_depth.saturating_sub(1);
                    }
                    Tok::PipeGt if group_depth == 0 => return Err(Diagnostic::new(
                        token.pos, "E_PIPE_DIRECTION",
                        "mixing '<|' and '|>' without parentheses is ambiguous",
                    )),
                    _ => {}
                }
            }
            self.grow(1)?;
            args.insert(0, argument);
            c = Expr { kind: ExprKind::Call(name, args), pos };
            self.height -= 1;
        }
        match self.peek() {
            Tok::Pipe => {
                return Err(Diagnostic::new(
                    self.pos(),
                    "E_UNSUPPORTED",
                    "'|' is a boolean OR only inside an if/while condition; use Or(a, b) elsewhere",
                ))
            }
            Tok::Question => {
                let pos = self.pos();
                self.advance();
                let a = self.parse_expr()?;
                self.expect(Tok::Colon, "':'")?;
                self.enter()?;
                let b = self.parse_ternary();
                self.leave();
                return Ok(Expr {
                    kind: ExprKind::Ternary(Box::new(c), Box::new(a), Box::new(b?)),
                    pos,
                });
            }
            _ => {}
        }
        Ok(c)
    }

    fn parse_equality(&mut self) -> R<Expr> {
        let mut links = 0;
        let mut left = self.parse_comparison()?;
        loop {
            let pos = self.pos();
            let op = match self.peek() {
                Tok::EqEq => BinOp::Eq,
                Tok::NotEq => BinOp::Ne,
                Tok::Ident(s) if s == "eq" => BinOp::Eq,
                Tok::Ident(s) if s == "neq" => BinOp::Ne,
                Tok::Bang if self.word_at(1) == Some("eq") => {
                    self.advance();
                    BinOp::Ne
                }
                Tok::Ident(s) if s == "is" && self.word_at(1) == Some("omitted") => {
                    if !matches!(&left.kind, ExprKind::Var(_)) {
                        return Err(Diagnostic::new(pos, "E_OMISSION_PROVENANCE", "is omitted requires a formal binding"));
                    }
                    self.advance();
                    self.advance();
                    self.grow(1)?;
                    links += 1;
                    left = Expr { kind: ExprKind::Call("\0is_omitted".into(), vec![left]), pos };
                    continue;
                }
                Tok::Ident(s) if s == "is" => return Err(unsupported(pos, "the identity operator 'is'")),
                _ => break,
            };
            self.advance();
            self.grow(1)?;
            links += 1;
            let right = self.parse_comparison()?;
            left = Expr {
                kind: ExprKind::Binary(op, Box::new(left), Box::new(right)),
                pos,
            };
        }
        self.height -= links;
        Ok(left)
    }

    fn parse_comparison(&mut self) -> R<Expr> {
        let mut links = 0;
        let mut left = self.parse_additive()?;
        loop {
            let pos = self.pos();
            let op = match self.peek() {
                Tok::Lt => BinOp::Lt,
                Tok::Le => BinOp::Le,
                Tok::Gt => BinOp::Gt,
                Tok::Ge => BinOp::Ge,
                Tok::Ident(s) if s == "as" || s == "matches" => return Err(unsupported(pos, &format!("'{s}'"))),
                _ => break,
            };
            self.advance();
            self.grow(1)?;
            links += 1;
            let right = self.parse_additive()?;
            left = Expr {
                kind: ExprKind::Binary(op, Box::new(left), Box::new(right)),
                pos,
            };
        }
        self.height -= links;
        Ok(left)
    }

    fn parse_additive(&mut self) -> R<Expr> {
        let mut links = 0;
        let mut left = self.parse_multiplicative()?;
        loop {
            let pos = self.pos();
            let op = match self.peek() {
                Tok::Plus => BinOp::Add,
                Tok::Minus => BinOp::Sub,
                _ => break,
            };
            self.advance();
            self.grow(1)?;
            links += 1;
            let right = self.parse_multiplicative()?;
            left = Expr {
                kind: ExprKind::Binary(op, Box::new(left), Box::new(right)),
                pos,
            };
        }
        self.height -= links;
        Ok(left)
    }

    fn parse_multiplicative(&mut self) -> R<Expr> {
        let mut links = 0;
        let mut left = self.parse_unary()?;
        loop {
            let pos = self.pos();
            let op = match self.peek() {
                Tok::Star => BinOp::Mul,
                Tok::Slash => BinOp::Div,
                _ => break,
            };
            self.advance();
            self.grow(1)?;
            links += 1;
            let right = self.parse_unary()?;
            left = Expr {
                kind: ExprKind::Binary(op, Box::new(left), Box::new(right)),
                pos,
            };
        }
        self.height -= links;
        Ok(left)
    }

    fn parse_unary(&mut self) -> R<Expr> {
        self.enter()?;
        let r = self.parse_unary_inner();
        self.leave();
        r
    }

    fn parse_unary_inner(&mut self) -> R<Expr> {
        let pos = self.pos();
        // The internal name cannot be spelled by the source lexer. Keep
        // the modes distinct and preserve ordinary logical negation.
        if self.is_word("copy") && *self.peek_at(1) == Tok::Bang {
            let bang = self.toks[self.i + 1].pos;
            self.advance();
            self.advance();
            if bang.line != pos.line || bang.col != pos.col + 4 {
                return Err(Diagnostic::new(pos, "E_SYNTAX", "copy! requires an adjacent bang"));
            }
            let deep = *self.peek() == Tok::Bang && self.pos().line == bang.line
                && self.pos().col == bang.col + 1;
            if deep {
                let second = self.advance().pos;
                if *self.peek() == Tok::Bang && self.pos().line == second.line
                    && self.pos().col == second.col + 1 {
                    return Err(Diagnostic::new(pos, "E_TYPE", "copy!!! is not a copy operator"));
                }
            }
            let inner = self.parse_unary()?;
            let name = if deep { "$copy_deep" } else { "$copy_shallow" };
            return Ok(Expr { kind: ExprKind::Call(name.to_owned(), vec![inner]), pos });
        }
        let op = match self.peek() {
            Tok::Minus => UnOp::Neg,
            Tok::Plus => UnOp::Plus,
            Tok::Bang | Tok::UnicodeNot => UnOp::Not,
            Tok::Amp => return Err(unsupported(pos, "borrow expressions")),
            Tok::PlusPlus | Tok::MinusMinus => {
                return Err(Diagnostic::new(
                    pos,
                    "E_UNSUPPORTED",
                    "'++' and '--' exist only in a for update clause",
                ))
            }
            Tok::Ident(s) if s == "await" => return Err(unsupported(pos, "'await'")),
            Tok::Ident(s) if s == "trap" => {
                self.advance();
                let inner = self.parse_unary()?;
                return Ok(Expr { kind: ExprKind::Trap(Box::new(inner)), pos });
            }
            _ => return self.parse_postfix(),
        };
        self.advance();
        let inner = self.parse_unary()?;
        Ok(Expr {
            kind: ExprKind::Unary(op, Box::new(inner)),
            pos,
        })
    }

    fn parse_direct_args(&mut self, name: &str) -> R<Vec<Expr>> {
        if self.named_literal_mode.is_none()
            || !matches!(self.peek_at(1), Tok::Ident(_))
            || !matches!(self.peek_at(2), Tok::Assign | Tok::Colon) {
            return self.parse_args();
        }
        let pos = self.pos();
        if name.contains('.') || matches!(name, "And" | "Or" | "Xor" | "Ok" | "Err" | "Some" | "None" | "Error") {
            return Err(unsupported(pos,"named literals on builtins"));
        }
        self.expect(Tok::LParen,"'('")?;
        let mut labels = Vec::new();
        let mut args = Vec::new();
        loop {
            let label = match self.peek().clone() {
                Tok::Ident(s) if !is_reserved(&s) => s,
                _ => return Err(Diagnostic::new(self.pos(),"E_NAMED_LITERAL","expected argument label")),
            };
            self.advance();
            if !self.eat(&Tok::Assign) && !self.eat(&Tok::Colon) {
                return Err(Diagnostic::new(self.pos(),"E_NAMED_LITERAL","named and positional arguments cannot mix"));
            }
            if labels.contains(&label) {
                return Err(Diagnostic::new(self.pos(),"E_NAMED_LITERAL","duplicate argument label"));
            }
            let start = self.i;
            let arg = self.parse_expr()?;
            if self.i != start + 1 || !matches!(&arg.kind,ExprKind::Int(_) | ExprKind::Bool(_)) {
                return Err(unsupported(arg.pos,"named arguments require single int/bool literal tokens in this profile"));
            }
            labels.push(label);
            args.push(arg);
            if args.len() > MAX_PARAMS {
                return Err(Diagnostic::new(pos,"E_SOURCE_LIMIT","too many named call arguments"));
            }
            if !self.eat(&Tok::Comma) {break;}
        }
        self.expect(Tok::RParen,"')' to close the call")?;
        self.named_literal_calls += 1;
        match &self.named_literal_mode {
            Some(NamedLiteralMode::Collect) => Ok(args),
            Some(NamedLiteralMode::Bind(signatures)) => {
                let formals = signatures.get(name).ok_or_else(||
                    Diagnostic::new(pos,"E_NAMED_LITERAL","unknown named-call declaration"))?;
                if formals.len()!=args.len() {
                    return Err(Diagnostic::new(pos,"E_ARITY","named arguments must cover the entire signature"));
                }
                formals.iter().map(|formal| {
                    let i=labels.iter().position(|label|label==formal).ok_or_else(||
                        Diagnostic::new(pos,"E_NAMED_LITERAL",format!("missing argument '{formal}'")))?;
                    Ok(args[i].clone())
                }).collect()
            }
            None => unreachable!(),
        }
    }

    // Bounded, literal-led root invocation. No guessing from argument
    // counts or type lookup; binary operators and typed declarations retain
    // their existing syntax. Grouping creates an explicit expression root.
    fn parse_bare_root(&mut self, grouped: bool) -> R<Expr> {
        let pos = self.pos();
        let receiver = match self.peek() {
            Tok::Ident(name) if !is_reserved(name) => name.clone(),
            _ => return self.parse_expr(),
        };
        let member = if *self.peek_at(1) == Tok::Dot {
            match self.peek_at(2) {
                Tok::Ident(name) if !is_reserved(name) => Some(name.clone()),
                _ => return self.parse_expr(),
            }
        } else { None };
        // The existing stdio/builtin qualified path has its own lowering.
        // Do not widen that admission here.
        if member.is_some() && receiver == "stdio" { return self.parse_expr(); }
        let prefix = if member.is_some() { 3 } else { 1 };
        let previous = &self.toks[self.i + prefix - 1];
        let Some(first) = self.toks.get(self.i + prefix) else { return self.parse_expr(); };
        let name = member.as_ref().unwrap_or(&receiver);
        if first.pos.line < previous.pos.line
            || (first.pos.line == previous.pos.line
                && first.pos.col <= previous.pos.col.saturating_add(name.chars().count() as u32))
            || !(matches!(&first.tok, Tok::Int(_) | Tok::Float(_) | Tok::Str(_))
                || matches!(&first.tok, Tok::Ident(n) if n == "true" || n == "false")) {
            return self.parse_expr();
        }
        let call_pos = if member.is_some() { self.toks[self.i + 1].pos } else { pos };
        for _ in 0..prefix { self.advance(); }
        let mut args = Vec::new();
        loop {
            if args.len() >= MAX_PARAMS {
                return Err(Diagnostic::new(self.pos(), "E_SOURCE_LIMIT", "too many bare-call arguments"));
            }
            if matches!(self.peek(), Tok::Ident(_)) && *self.peek_at(1) == Tok::Colon {
                return Err(unsupported(self.pos(), "named arguments"));
            }
            let start = self.i;
            let arg = self.parse_expr()?;
            let mut depth = 0usize;
            for t in &self.toks[start..self.i] {
                match t.tok {
                    Tok::LParen | Tok::LBracket | Tok::LBrace => depth += 1,
                    Tok::RParen | Tok::RBracket | Tok::RBrace => depth = depth.saturating_sub(1),
                    Tok::PipeGt if depth == 0 => return Err(Diagnostic::new(
                        t.pos, "E_SYNTAX", "group a pipeline argument or the whole bare call")),
                    _ => {}
                }
            }
            args.push(arg);
            if !self.eat(&Tok::Comma) { break; }
        }
        let required = if grouped { Tok::RParen } else { Tok::Semi };
        if *self.peek() != required {
            return Err(Diagnostic::new(self.pos(), "E_SYNTAX",
                if grouped { "grouped bare call requires ')'" }
                else { "bare call statement requires an explicit ';'" }));
        }
        let kind = match member {
            Some(name) => ExprKind::MethodCall(
                Box::new(Expr { kind: ExprKind::Var(receiver), pos }), name, args),
            None => ExprKind::Call(receiver, args),
        };
        Ok(Expr { kind, pos: call_pos })
    }

    /// Call arguments after `(` up to and including `)`.
    fn parse_args(&mut self) -> R<Vec<Expr>> {
        self.expect(Tok::LParen, "'('")?;
        let mut args = Vec::new();
        if *self.peek() != Tok::RParen {
            loop {
                let label = if self.struct_target && matches!(self.peek(), Tok::Ident(_))
                    && matches!(self.peek_at(1), Tok::Colon | Tok::Assign) {
                    let (label, pos) = self.ident("an argument label")?;
                    self.advance();
                    Some((label, pos))
                } else { None };
                if label.is_none() && matches!(self.peek(), Tok::Ident(_)) && *self.peek_at(1) == Tok::Colon {
                    return Err(unsupported(self.pos(), "named arguments"));
                }
                if *self.peek() == Tok::Dot {
                    return Err(unsupported(self.pos(), "spread arguments"));
                }
                let arg_pos = self.pos();
                if self.is_word("mut") {
                    return Err(Diagnostic::new(arg_pos, "E_CALLSITE_MUT_REQUIRES_BORROW",
                        "use borrow! at the call site and mut on the parameter"));
                }
                let exclusive = self.is_word("borrow") && *self.peek_at(1) == Tok::Bang;
                if exclusive {
                    self.advance();
                    self.advance();
                    self.eat_word("mut");
                }
                // Only a bare positional token can be a hole. Preserve its
                // identifier until the caller's lexical scope is available.
                let hole = self.struct_target && !exclusive
                    && matches!(self.word_at(0), Some("omit" | "_"))
                    && matches!(self.peek_at(1), Tok::Comma | Tok::RParen);
                let arg = self.parse_expr()?;
                let arg = if hole {
                    Expr { kind: ExprKind::Call(STRUCT_HOLE.into(), vec![arg]), pos: arg_pos }
                } else if exclusive {
                    Expr { kind: ExprKind::Call("$mut_arg".to_string(), vec![arg]), pos: arg_pos }
                } else { arg };
                args.push(if let Some((label, pos)) = label {
                    Expr { kind: ExprKind::Call(format!("{STRUCT_LABEL}{label}"), vec![arg]), pos }
                } else { arg });
                if args.len() > MAX_PARAMS {
                    return Err(Diagnostic::new(self.pos(), "E_SOURCE_LIMIT", "too many call arguments"));
                }
                if !self.eat(&Tok::Comma) {
                    break;
                }
            }
        }
        self.expect(Tok::RParen, "')' to close the call")?;
        Ok(args)
    }

    fn parse_postfix(&mut self) -> R<Expr> {
        let mut chain = 0u32;
        let r = self.parse_postfix_chain(&mut chain);
        // member links nest one tree level each, like operator chain links
        self.height -= chain;
        r
    }

    // A '?' is ternary only when a top-level ':' follows its true arm.
    // Otherwise it is postfix propagation. Stop at the current expression
    // boundary and do not accidentally search into the next statement.
    fn question_opens_ternary(&self) -> bool {
        let mut depth = 0usize;
        for t in self.toks.iter().skip(self.i + 1) {
            match &t.tok {
                Tok::LParen | Tok::LBracket | Tok::LBrace => depth += 1,
                Tok::RParen | Tok::RBracket | Tok::RBrace if depth == 0 => return false,
                Tok::RParen | Tok::RBracket | Tok::RBrace => depth -= 1,
                Tok::Colon if depth == 0 => return true,
                Tok::Semi | Tok::Comma | Tok::Eof if depth == 0 => return false,
                Tok::Ident(w) if depth == 0 && matches!(
                    w.as_str(), "fi" | "end" | "done" | "elif" | "elseif" | "else"
                ) => return false,
                _ => {}
            }
        }
        false
    }

    fn parse_postfix_chain(&mut self, chain: &mut u32) -> R<Expr> {
        let pos = self.pos();
        let mut e = self.parse_primary()?;
        loop {
            match self.peek() {
                Tok::LParen => {
                    let name = match &e.kind {
                        ExprKind::Var(n) => n.clone(),
                        _ => return Err(unsupported(self.pos(), "calling a computed value")),
                    };
                    let args = self.parse_direct_args(&name)?;
                    e = Expr {
                        kind: ExprKind::Call(name, args),
                        pos,
                    };
                    if matches!(self.peek(), Tok::LParen) {
                        return Err(unsupported(self.pos(), "calling a computed value"));
                    }
                }
                Tok::Dot => {
                    let dot = self.pos();
                    if let ExprKind::Var(base) = &e.kind {
                        if base == "stdio" {
                            if let Some(m @ ("print" | "println")) = self.word_at(1) {
                                let qualified = format!("stdio.{m}");
                                self.advance();
                                self.advance();
                                if *self.peek() != Tok::LParen {
                                    return Err(self.expected("'('"));
                                }
                                e = Expr {
                                    kind: ExprKind::Var(qualified),
                                    pos,
                                };
                                continue;
                            }
                        }
                    }
                    if matches!(&e.kind, ExprKind::Var(b) if b == "Integer") && *self.peek_at(2) == Tok::LParen {
                        if self.word_at(1) != Some("div_trunc") {
                            return Err(unsupported(dot, "Integer operations other than Integer.div_trunc"));
                        }
                        self.advance();
                        self.advance();
                        let args: [Expr; 2] = self.parse_args()?.try_into().map_err(|args: Vec<Expr>| Diagnostic::new(
                            pos, "E_ARITY", format!("Integer.div_trunc takes 2 arguments, found {}", args.len())))?;
                        let [a, b] = args.map(Box::new);
                        self.grow(1)?;
                        *chain += 1;
                        e = Expr { kind: ExprKind::Binary(BinOp::DivTrunc, a, b), pos };
                        continue;
                    }
                    if matches!(&e.kind, ExprKind::Var(b) if b == "stdio") {
                        return Err(unsupported(dot, "stdio members other than print and println"));
                    }
                    self.advance();
                    let member = match self.peek().clone() {
                        Tok::Ident(m) if !is_reserved(&m) => m,
                        _ => return Err(self.expected("a member name after '.'")),
                    };
                    self.advance();
                    self.grow(1)?;
                    *chain += 1;
                    if *self.peek() == Tok::LParen {
                        let args = self.parse_args()?;
                        e = Expr {
                            kind: ExprKind::MethodCall(Box::new(e), member, args),
                            pos: dot,
                        };
                    } else {
                        e = Expr {
                            kind: ExprKind::Member(Box::new(e), member),
                            pos: dot,
                        };
                    }
                }
                Tok::LBracket if self.fixed_array_slots => {
                    let at = self.pos();
                    self.advance();
                    let negative = self.eat(&Tok::Minus);
                    let n = match self.peek() {
                        Tok::Int(Some(n)) if *n <= i64::MAX as u64 => *n as i64,
                        _ => return Err(unsupported(at, "fixed Array index requires a signed integer literal")),
                    };
                    self.advance();
                    self.expect(Tok::RBracket, "']' after fixed Array index")?;
                    self.grow(1)?;
                    *chain += 1;
                    e = Expr { kind: ExprKind::Member(Box::new(e),
                        format!("{}{}", crate::array_slot_guest::CELL, if negative { -n } else { n })), pos: at };
                }
                Tok::LBracket => return Err(unsupported(self.pos(), "indexing")),
                Tok::Question if !self.question_opens_ternary() => {
                    let question = self.pos();
                    self.advance();
                    self.grow(1)?;
                    *chain += 1;
                    e = Expr { kind: ExprKind::Propagate(Box::new(e)), pos: question };
                }
                Tok::Question => break, // true ternary: parsed by parse_ternary

                _ => break,
            }
        }
        if let ExprKind::Var(n) = &e.kind {
            if n.contains('.') {
                return Err(self.expected("'('"));
            }
        }
        Ok(e)
    }

    fn parse_primary(&mut self) -> R<Expr> {
        let pos = self.pos();
        let t = self.peek().clone();
        let kind = match t {
            Tok::Int(v) => {
                self.advance();
                ExprKind::Int(v)
            }
            Tok::Str(s) => {
                self.advance();
                ExprKind::Str(s)
            }
            Tok::Float(bits) => {
                self.advance();
                ExprKind::Float(bits)
            }
            Tok::LParen => {
                self.advance();
                let inner = if self.cond > 0 { self.parse_cond()? } else { self.parse_bare_root(true)? };
                if *self.peek() == Tok::Comma {
                    return Err(unsupported(self.pos(), "tuples"));
                }
                self.expect(Tok::RParen, "')'")?;
                return Ok(Expr { kind: inner.kind, pos });
            }
            Tok::Ident(s) => match s.as_str() {
                // Virtual construction has no receiver or static method lookup.
                // Keep explicit make's private marker until nominal resolution.
                _ if (*self.peek_at(1) == Tok::ColonColon && matches!(self.word_at(2), Some("new" | "make")))
                    || (self.scalar_owners.contains(&s) && *self.peek_at(1) == Tok::Lt
                        && *self.peek_at(4) == Tok::ColonColon && self.word_at(5) == Some("make")) => {
                    let (owner, _) = self.ident("a nominal construction owner")?;
                    let owner = self.specialized_owner(owner)?;
                    self.advance(); // ::
                    let make = self.is_word("make");
                    // This profile admits only attached struct declarations.
                    // Never defer a wrong-kind call to scalar expression lowering.
                    if make != self.struct_value_bindings.is_some() {
                        return Err(Diagnostic::new(pos, "E_TYPE",
                            if make { "::make requires an attached value struct" }
                            else { "::new requires an identity class" }));
                    }
                    self.advance(); // new or make
                    if make && self.eat(&Tok::LBrace) {
                        let mut fields = Vec::new();
                        if !self.eat(&Tok::RBrace) {
                            loop {
                                if fields.len() >= MAX_PARAMS {
                                    return Err(Diagnostic::new(self.pos(), "E_SOURCE_LIMIT", "too many positional fields"));
                                }
                                fields.push(self.parse_expr()?);
                                if !self.eat(&Tok::Comma) { break; }
                            }
                            self.expect(Tok::RBrace, "'}' after positional fields")?;
                        }
                        ExprKind::Call(format!("{STRUCT_SHAPE_PREFIX}{owner}"), fields)
                    } else if make {
                        ExprKind::Call(format!("{STRUCT_MAKE_PREFIX}{owner}"), self.parse_args()?)
                    } else {
                        ExprKind::New(owner, self.parse_args()?)
                    }
                }
                "Array" if self.fixed_array_slots && *self.peek_at(1) == Tok::Dot
                    && self.word_at(2) == Some("of") => {
                    self.advance(); self.advance(); self.advance();
                    ExprKind::New(crate::array_slot_guest::INTERNAL.to_string(), self.parse_args()?)
                }
                "true" => {
                    self.advance();
                    ExprKind::Bool(true)
                }
                "false" => {
                    self.advance();
                    ExprKind::Bool(false)
                }
                "null" => return Err(Diagnostic::new(pos, "E_NULL", "AttoLang has no null value; use Option<T>")),
                "self" if self.in_actor && *self.peek_at(1) == Tok::Dot
                    && self.word_at(2) == Some("handle_state") && *self.peek_at(3) == Tok::LParen => {
                    self.advance();
                    self.advance();
                    self.parse_handle_state()?
                }
                // A bare call finds the actor's own intrinsic first.
                "handle_state" if self.in_actor && *self.peek_at(1) == Tok::LParen => self.parse_handle_state()?,
                "self" => {
                    self.advance();
                    ExprKind::SelfRef
                }
                "make" if self.struct_value_bindings.is_some()
                    && matches!(self.peek_at(1), Tok::Ident(_)) && *self.peek_at(2) == Tok::LParen => {
                    self.advance();
                    let (owner, _) = self.ident("a nominal struct name after 'make'")?;
                    let args = self.parse_args()?;
                    ExprKind::Call(format!("{STRUCT_MAKE_PREFIX}{owner}"), args)
                }
                "new" => {
                    self.advance();
                    let (class, _) = self.ident("a class name after 'new'")?;
                    if *self.peek() == Tok::Lt {
                        return Err(unsupported(self.pos(), "generic class instantiation"));
                    }
                    if *self.peek() != Tok::LParen {
                        return Err(self.expected("'(' after the class name"));
                    }
                    let args = self.parse_args()?;
                    ExprKind::New(class, args)
                }
                "spawn" => {
                    self.advance();
                    let (actor, _) = self.ident("an actor name after 'spawn'")?;
                    self.expect(Tok::LParen, "'(' after the actor name")?;
                    if *self.peek() != Tok::RParen {
                        return Err(Diagnostic::new(
                            self.pos(),
                            "E_ACTOR",
                            format!(
                                "actor '{actor}' does not accept constructor/startup arguments; initialize actor-local state with fields"
                            ),
                        ));
                    }
                    self.advance();
                    let values = if self.eat_word("with") { self.parse_spawn_options()? } else { Vec::new() };
                    ExprKind::Spawn(actor, values)
                }
                "sync" => {
                    self.advance();
                    self.expect_word("task")?;
                    let declared = if self.eat(&Tok::Lt) {
                        let payload = self.parse_type()?;
                        self.expect(Tok::Gt, "'>' after task payload type")?;
                        Some(payload)
                    } else {
                        None
                    };
                    let mut prelude = self.parse_block()?;
                    let result = if matches!(prelude.last(), Some(Stmt::Return(..))) {
                        match prelude.pop() {
                            Some(Stmt::Return(expr, _)) => expr.map(Box::new),
                            _ => unreachable!("checked terminal return"),
                        }
                    } else {
                        None
                    };
                    if !prelude.iter().all(inline_task_pure_stmt)
                        || result.as_ref().is_some_and(|v| !inline_task_pure_expr(v)) {
                        return Err(unsupported(pos,
                            "sync task requires a proven non-suspending scalar body; continuation, cleanup and nested exits are not lowered"));
                    }
                    ExprKind::InlineTask { declared, prelude, result }
                }
                "task" if matches!(self.peek_at(1), Tok::Lt | Tok::LBrace) => {
                    return Err(unsupported(pos, "task expression: typed Future, scoped cancellation and lock cleanup"));
                }
                "await" | "super" | "match" | "select" | "readch" | "writech" | "obj" | "arr" | "typeof" => {
                    return Err(unsupported(pos, &format!("'{s}' expressions")))
                }
                w if is_reserved(w) => {
                    return Err(Diagnostic::new(
                        pos,
                        "E_SYNTAX",
                        format!("expected an expression, found keyword '{w}'"),
                    ))
                }
                _ => {
                    self.advance();
                    if *self.peek() == Tok::Lt && self.looks_generic() {
                        return Err(unsupported(self.pos(), "generic calls"));
                    }
                    ExprKind::Var(s)
                }
            },
            Tok::Pipe => return Err(unsupported(pos, "lambdas")),
            Tok::LBracket => return Err(unsupported(pos, "sequence literals")),
            Tok::LBrace => return Err(unsupported(pos, "record literals")),
            _ => return Err(self.expected("an expression")),
        };
        Ok(Expr { kind, pos })
    }

    fn is_state_loan(&self, e: &Expr) -> bool {
        matches!(&e.kind, ExprKind::Var(n) if self.state_loan.as_ref() == Some(n))
    }

    /// `handle_state(critical-read |s| -> expr)`, or `critical-write` and/or a
    /// braced body. Only the shape is settled here; the checker decides what a
    /// guard may do.
    fn parse_handle_state(&mut self) -> R<ExprKind> {
        self.advance();
        self.expect(Tok::LParen, "'(' after handle_state")?;
        let write = match (self.word_at(0), self.peek_at(1), self.word_at(2)) {
            (Some("critical"), Tok::Minus, Some("read")) => false,
            (Some("critical"), Tok::Minus, Some("write")) => true,
            _ => return Err(Diagnostic::new(self.pos(), "E_SEALED",
                "handle_state requires 'critical-read' or 'critical-write'")),
        };
        // `critical-read` is one word; the lexer splits it at the hyphen.
        let (word, hyphen, mode) = (self.toks[self.i].pos, self.toks[self.i + 1].pos, self.toks[self.i + 2].pos);
        if (hyphen.line, hyphen.col) != (word.line, word.col + 8) || (mode.line, mode.col) != (word.line, word.col + 9) {
            return Err(Diagnostic::new(hyphen, "E_SYNTAX",
                "critical-read and critical-write are written without spaces around '-'"));
        }
        for _ in 0..3 { self.advance(); }
        self.expect(Tok::Pipe, "'|' before the state name")?;
        let (state, at) = self.ident("a name for the state")?;
        if matches!(state.as_str(), "_" | "handle_state") {
            return Err(Diagnostic::new(at, "E_SEALED", "handle_state must bind a distinct state name"));
        }
        self.expect(Tok::Pipe, "'|' after the state name")?;
        self.expect(Tok::Arrow, "'->' before the handle_state body")?;
        let outer = self.state_loan.replace(state.clone());
        let parsed = if *self.peek() == Tok::LBrace {
            self.parse_block().map(|mut body| {
                let result = match body.last() {
                    Some(Stmt::Return(..)) => match body.pop() {
                        Some(Stmt::Return(value, _)) => value.map(Box::new),
                        _ => unreachable!("checked final return"),
                    },
                    _ => None,
                };
                (body, result)
            })
        } else {
            self.parse_expr().map(|value| (Vec::new(), Some(Box::new(value))))
        };
        self.state_loan = outer;
        let (body, result) = parsed?;
        self.expect(Tok::RParen, "')' to close handle_state")?;
        Ok(ExprKind::HandleState { write, state, body, result })
    }

    /// `f<int>(..)` heuristic: `<` Type `>` `(`.
    fn looks_generic(&self) -> bool {
        matches!(self.peek_at(1), Tok::Ident(_)) && *self.peek_at(2) == Tok::Gt && *self.peek_at(3) == Tok::LParen
    }
}

// The initial executable inline-task profile is deliberately effect-free.
// In particular, a call is not proven transitive-no-susp just because it has
// a scalar return. This predicate runs over parsed AST nodes, never source
// text, so comments/strings cannot bypass admission.
fn inline_task_pure_expr(e: &Expr) -> bool {
    match &e.kind {
        ExprKind::Int(_) | ExprKind::Bool(_) | ExprKind::Var(_) => true,
        ExprKind::Unary(_, inner) => inline_task_pure_expr(inner),
        ExprKind::Binary(_, a, b) => inline_task_pure_expr(a) && inline_task_pure_expr(b),
        ExprKind::Ternary(c, a, b) => inline_task_pure_expr(c)
            && inline_task_pure_expr(a) && inline_task_pure_expr(b),
        ExprKind::InlineTask { prelude, result, .. } => prelude.iter().all(inline_task_pure_stmt)
            && result.as_ref().is_none_or(|x| inline_task_pure_expr(x)),
        _ => false,
    }
}

fn inline_task_pure_stmt(stmt: &Stmt) -> bool {
    match stmt {
        Stmt::Bind { init, .. } => inline_task_pure_expr(init),
        Stmt::Assign { value, .. } => inline_task_pure_expr(value),
        Stmt::Expr(value) => inline_task_pure_expr(value),
        Stmt::Block(body) => body.iter().all(inline_task_pure_stmt),
        Stmt::If { arms, otherwise, .. } => arms.iter().all(|(test, body)|
            inline_task_pure_expr(test) && body.iter().all(inline_task_pure_stmt))
            && otherwise.as_ref().is_none_or(|body| body.iter().all(inline_task_pure_stmt)),
        _ => false,
    }
}

fn incr(name: String, pos: Pos, op: BinOp) -> Stmt {
    let var = Expr {
        kind: ExprKind::Var(name.clone()),
        pos,
    };
    let one = Expr {
        kind: ExprKind::Int(Some(1)),
        pos,
    };
    Stmt::Assign {
        name,
        value: Expr {
            kind: ExprKind::Binary(op, Box::new(var), Box::new(one)),
            pos,
        },
        arrow: false,
        pos,
    }
}

fn describe(t: &Tok) -> String {
    match t {
        Tok::Ident(s) => format!("'{s}'"),
        Tok::Int(_) => "an integer".into(),
        Tok::Str(_) => "a string".into(),
        Tok::Eof => "end of input".into(),
        other => {
            let s = match other {
                Tok::LParen => "(",
                Tok::RParen => ")",
                Tok::LBrace => "{",
                Tok::RBrace => "}",
                Tok::LBracket => "[",
                Tok::RBracket => "]",
                Tok::Semi => ";",
                Tok::Comma => ",",
                Tok::Colon => ":",
                Tok::ColonColon => "::",
                Tok::Arrow => "->",
                Tok::Bullet => "•",
                Tok::Dot => ".",
                Tok::Assign => "=",
                Tok::EqEq => "==",
                Tok::NotEq => "!=",
                Tok::Lt => "<",
                Tok::Le => "<=",
                Tok::Gt => ">",
                Tok::Ge => ">=",
                Tok::Plus => "+",
                Tok::PlusPlus => "++",
                Tok::PlusAssign => "+=",
                Tok::Minus => "-",
                Tok::MinusMinus => "--",
                Tok::Star => "*",
                Tok::YieldStar => "yield*",
                Tok::Slash => "/",
                Tok::Bang => "!",
                Tok::UnicodeNot => "¬",
                Tok::Question => "?",
                Tok::Pipe => "|",
                Tok::PipeGt => "|>",
                Tok::PipeLt => "<|",
                Tok::Amp => "&",
                Tok::Caret => "^",
                Tok::At => "@",
                _ => "?",
            };
            format!("'{s}'")
        }
    }
}

// Syntax preview only. No AST capable of executing an actor effect is emitted.
#[derive(Debug, PartialEq, Eq)]
pub struct LifecycleSyntax {
    pub binding: Option<String>,
    pub operation: String,
    pub operand: String,
    pub destination: Option<String>,
}

impl Parser {
    fn lifecycle_adjacent(&self, n: usize) -> bool {
        let Some(a) = self.toks.get(self.i + n) else { return false; };
        let Some(b) = self.toks.get(self.i + n + 1) else { return false; };
        a.pos.line == b.pos.line && a.pos.col.checked_add(1) == Some(b.pos.col)
    }

    fn lifecycle_start(&self) -> bool {
        let n = if self.is_word("const") && *self.peek_at(2) == Tok::Assign {
            3
        } else {
            0
        };
        matches!(
            self.word_at(n),
            Some(
                "checkpoint"
                    | "fork"
                    | "migrate"
                    | "hibernate"
                    | "restore"
                    | "suspend"
                    | "resume"
                    | "terminate"
            )
        ) && *self.peek_at(n + 1) == Tok::Bang
            && !(self.word_at(n + 2) == Some("eq") && self.lifecycle_adjacent(n + 1))
    }

    /// Exactly one statement. Reject trailing tokens even on direct API use.
    pub fn parse_lifecycle_preview(&mut self) -> R<LifecycleSyntax> {
        let syntax = self.lifecycle_statement()?;
        self.expect(Tok::Eof, "end of lifecycle preview")?;
        Ok(syntax)
    }

    fn lifecycle_statement(&mut self) -> R<LifecycleSyntax> {
        if !self.lifecycle_start() {
            return Err(self.expected("an actor lifecycle operation"));
        }
        let binding = if self.eat_word("const") {
            let name = self.ident("a result name")?.0;
            self.expect(Tok::Assign, "'='")?;
            Some(name)
        } else {
            None
        };
        let pos = self.pos();
        let op = self.word_at(0).ok_or_else(|| self.expected("operation"))?.to_owned();
        self.advance();
        if self.pos().line != pos.line
            || Some(self.pos().col) != pos.col.checked_add(op.len() as u32)
        {
            return Err(Diagnostic::new(
                self.pos(),
                "E_BANG_KEYWORD_WHITESPACE",
                "attach ! to the actor operation",
            ));
        }
        self.advance();
        if matches!(op.as_str(), "checkpoint" | "fork") != binding.is_some() {
            return Err(Diagnostic::new(
                pos,
                "E_SYNTAX",
                "only checkpoint! and fork! take a const result in this preview",
            ));
        }
        let operand = if !matches!(op.as_str(), "fork" | "restore") && self.eat_word("actor") {
            "actor".to_owned()
        } else {
            self.ident("a lifecycle operand")?.0
        };
        let destination = if op == "migrate" {
            self.expect(Tok::Comma, "',' before destination")?;
            Some(self.ident("a destination")?.0)
        } else {
            None
        };
        self.expect(Tok::Semi, "';' after lifecycle operation")?;
        Ok(LifecycleSyntax {
            binding,
            operation: op,
            operand,
            destination,
        })
    }
}

#[cfg(test)]
mod lifecycle_tests {
    use super::*;
    use crate::lexer::lex;
    fn preview(source: &str) -> R<LifecycleSyntax> {
        let mut p = Parser::new(lex(source)?);
        p.parse_lifecycle_preview()
    }
    #[test]
    fn lifecycle_forms() {
        for (src, name, arg, dest, binding) in [
            (
                "const snapshot = checkpoint! actor;",
                "checkpoint",
                "actor",
                None,
                Some("snapshot"),
            ),
            (
                "const replica = fork! snapshot;",
                "fork",
                "snapshot",
                None,
                Some("replica"),
            ),
            (
                "migrate! actor, destination;",
                "migrate",
                "actor",
                Some("destination"),
                None,
            ),
            ("hibernate! actor;", "hibernate", "actor", None, None),
            ("restore! snapshot;", "restore", "snapshot", None, None),
            ("suspend! actor;", "suspend", "actor", None, None),
            ("resume! actor;", "resume", "actor", None, None),
            ("terminate! actor;", "terminate", "actor", None, None),
        ] {
            let syntax = preview(src).unwrap();
            assert_eq!(
                (
                    syntax.operation.as_str(),
                    syntax.operand.as_str(),
                    syntax.destination.as_deref(),
                    syntax.binding.as_deref()
                ),
                (name, arg, dest, binding)
            );
            let mut p = Parser::new(lex(src).unwrap());
            assert_eq!(p.parse_stmt().err().unwrap().code, "E_UNSUPPORTED");
            for tail in ["!x", "!(x)", "! (x)", "!/*gap*/ x", " ! x"] {
                let bad = src.replace(&format!("! {arg}"), tail);
                assert!(preview(&bad).is_err(), "{bad}");
            }
            for cmp in ["!=", "!eq"] {
                let mut p = Parser::new(lex(&format!("{name}{cmp} other")).unwrap());
                assert!(!p.lifecycle_start());
                p.parse_expr().unwrap();
                assert_eq!(p.peek(), &Tok::Eof);
            }
        }
    }
    #[test]
    fn lifecycle_exact_input() {
        for bad in ["migrate! a, b; resume! a;", "resume! actor; 0", "terminate! actor;;",
            "const actor = checkpoint! a;", "restore! actor;", "migrate! actor, actor;",
            "const x = fork! return;", "resume! a.b;", "resume! a();"] {
            assert!(preview(bad).is_err(), "{bad}");
        }
        for gap in [" ", "\t", "\r", "\n", "\r\n", "\u{b}", "\u{c}", " /*gap*/ "] {
            assert!(preview(&format!("resume!{gap}a;")).is_ok());
        }
        let mut p = Parser::new(lex("pub fnc main(): int { resume! actor; return 0; }").unwrap());
        assert_eq!(p.parse_program().err().unwrap().code, "E_UNSUPPORTED");
    }

    #[test]
    fn lifecycle_arity() {
        for s in [
            "migrate! a;",
            "migrate! a b;",
            "migrate! a, b, c;",
            "migrate! a, ;",
            "restore! ;",
            "resume! a, b;",
            "const x = fork! s, t;",
            "const x = migrate! a, b;",
            "checkpoint! a;",
            "suspend! a",
        ] {
            assert!(preview(s).is_err(), "{s}");
        }
    }
}
