// Hosted, straight-line integer signals. Both entry points use this parser.
use crate::lexer;
use lexer::Tok::*;
use std::collections::{BTreeMap, BTreeSet};

pub fn uses_signals(tokens: &[lexer::Token]) -> bool {
    tokens.windows(3).any(|w| {
        matches!((&w[0].tok, &w[1].tok, &w[2].tok),
            (Assign, Ident(name), Lt) if name == "Signal")
    })
}

type R<T> = Result<T, &'static str>;
struct Parser {
    // Strings in this closed profile can only originate at literal sites.
    // Equal decoded literals share a slot, never exposed as an integer.
    strings: BTreeMap<String, i64>,
    tokens: std::vec::IntoIter<lexer::Tok>,
}
fn id(s: &str) -> lexer::Tok {
    Ident(s.into())
}
impl Parser {
    fn next(&mut self) -> R<lexer::Tok> {
        self.tokens.next().ok_or("unexpected end")
    }
    fn take(&mut self, ts: &[lexer::Tok]) -> R<()> {
        for t in ts {
            if self.next()? != *t {
                return Err("unexpected token");
            }
        }
        Ok(())
    }
    fn name(&mut self) -> R<String> {
        if let Ident(s) = self.next()? {
            let reserved = concat!(
                "const let val return pub fnc int if else then end for while true false await self ",
                "define actor task match switch select void bool main mut class struct import from ",
                "as module namespace static try catch finally throw raise panic trap defer recover ",
                "break continue null new fi do done loop unsafe spawn rt susp suspends"
            );
            if s.len() <= 128
                && s.starts_with(|c: char| c.is_ascii_lowercase())
                && s.bytes()
                    .all(|c| c.is_ascii_lowercase() || c.is_ascii_digit() || c == b'_')
                && !reserved.split_whitespace().any(|k| k == s)
            {
                return Ok(s);
            }
        }
        Err("invalid local")
    }
    fn number(&mut self) -> R<i64> {
        match self.next()? {
            Int(Some(v)) => v.try_into().map_err(|_| "overflow"),
            _ => Err("expected integer"),
        }
    }
}
#[derive(Clone, Copy, PartialEq, Eq)]
enum Payload {
    Int,
    Bool,
    Text,
}

#[derive(Clone, Copy)]
struct Binding {
    slot: usize,
    read: bool,
    write: bool,
    payload: Payload,
}

#[derive(Clone, Copy)]
pub enum Op {
    Cell(usize, i64),
    Equal(usize, usize, i64),
    If(usize, bool),
    EndIf,
    Sum(usize, usize, usize),
    Notify(usize, usize),
    Product(usize, usize, i64),
    Offset(usize, usize, i64),
    Choose(usize, usize, usize, usize),
    Observe(usize, usize),
    Assign(usize, i64),
    Increase(usize, i64),
    Return(usize),
}

impl Parser {
    fn payload(&mut self) -> R<Payload> {
        self.take(&[Lt])?;
        let kind = match self.next()? {
            Ident(t) if t == "int" => Payload::Int,
            Ident(t) if t == "bool" => Payload::Bool,
            Ident(t) if t == "string" => Payload::Text,
            _ => return Err("unsupported signal payload"),
        };
        self.take(&[Gt])?;
        Ok(kind)
    }
    fn literal(&mut self, payload: Payload) -> R<i64> {
        match payload {
            Payload::Int => self.number(),
            Payload::Bool => match self.next()? {
                Ident(v) if v == "true" => Ok(1),
                Ident(v) if v == "false" => Ok(0),
                _ => Err("expected bool"),
            },
            Payload::Text => match self.next()? {
                Str(v) if v.len() <= lexer::MAX_STRING_BYTES => {
                    let slot = self.strings.len() as i64;
                    Ok(*self.strings.entry(v).or_insert(slot))
                }
                _ => Err("expected bounded string literal"),
            },
        }
    }
    fn read_slot(&mut self, names: &BTreeMap<String, Binding>, payload: Payload) -> R<usize> {
        let b = names.get(&self.name()?).ok_or("unknown input")?;
        if !b.read || b.payload != payload {
            return Err("invalid read or input type");
        }
        self.take(&[Dot, id("get"), LParen, RParen])?;
        Ok(b.slot)
    }
}

// Keep the ordinary lexer unchanged for non-reactive sources.
pub fn lex_for_dispatch(source: &str) -> Result<Vec<lexer::Token>, crate::diag::Diagnostic> {
    if source.contains(['\r', '\u{85}', '\u{2028}', '\u{2029}']) {
        if let Ok(tokens) = lexer::lex(&normalize_lines(source)) {
            if uses_signals(&tokens) {
                return Ok(tokens);
            }
        }
    }
    lexer::lex(source)
}

fn normalize_lines(source: &str) -> String {
    source
        .replace("\r\n", "\n")
        .replace(['\r', '\u{85}', '\u{2028}', '\u{2029}'], "\n")
}

// The bounded profile has no escaping handles or dynamic control flow.
// Resolve lifetimes and batch boundaries once for all three emitters.
#[derive(Default)]
struct Schedule {
    formulas: Vec<Op>,
    effects: Vec<(usize, usize)>,
    dirty: BTreeSet<usize>,
    scratch: BTreeSet<usize>,
    ops: Vec<Op>,
}

impl Schedule {
    fn define(&mut self, dst: usize, formula: Op) {
        self.ops.push(Op::Cell(dst, 0));
        self.formulas.push(formula);
        self.dirty.insert(dst);
    }

    fn invalidate(&mut self, input: usize) {
        // A previously skipped arm can still be dirty. Only propagate the
        // current write, never an unrelated dormant invalidation.
        let mut affected = BTreeSet::from([input]);
        for &op in &self.formulas {
            let (d, a, b, c) = dependencies(op);
            if [a, b, c].iter().any(|v| affected.contains(v)) {
                affected.insert(d);
                self.dirty.insert(d);
            }
        }
    }

    fn refresh(&mut self, mut needed: BTreeSet<usize>) {
        // Distinguish unconditional reads from potential reads. A selector
        // demands its flag and exactly one arm. A second consumer may still
        // demand the other arm independently.
        let mut certain = needed.clone();
        for &op in self.formulas.iter().rev() {
            let (d, a, b, c) = dependencies(op);
            if needed.contains(&d) && self.dirty.contains(&d) {
                needed.extend([a, b, c]);
                if certain.contains(&d) {
                    certain.insert(a);
                    if !matches!(op, Op::Choose(..)) {
                        certain.extend([b, c]);
                    }
                }
            }
        }
        // Equality predicates only read raw source cells. Their inputs
        // cannot throw, and their results must precede demand propagation.
        for &op in &self.formulas {
            if let Op::Equal(d, ..) = op {
                if needed.contains(&d) && self.dirty.remove(&d) {
                    self.ops.push(op);
                }
            }
        }
        let conditional: BTreeSet<_> = needed
            .difference(&certain)
            .copied()
            .filter(|d| self.dirty.contains(d))
            .collect();
        // Compiler-only demand bits occupy slots 64..128. Reset once per
        // refresh and OR incoming demands before evaluating shared ancestors.
        for &d in &conditional {
            self.ops.push(if self.scratch.insert(d) {
                Op::Cell(64 + d, 0)
            } else {
                Op::Assign(64 + d, 0)
            });
        }
        for &op in self.formulas.iter().rev() {
            let (d, a, b, c) = dependencies(op);
            if !needed.contains(&d) || !self.dirty.contains(&d) {
                continue;
            }
            let guarded = conditional.contains(&d);
            if guarded {
                self.ops.push(Op::If(64 + d, true));
            }
            if matches!(op, Op::Choose(..)) {
                for (arm, value) in [(b, true), (c, false)] {
                    if conditional.contains(&arm) {
                        self.ops
                            .extend([Op::If(a, value), Op::Assign(64 + arm, 1), Op::EndIf]);
                    }
                }
            } else {
                for input in BTreeSet::from([a, b, c]) {
                    if conditional.contains(&input) {
                        self.ops.push(Op::Assign(64 + input, 1));
                    }
                }
            }
            if guarded {
                self.ops.push(Op::EndIf);
            }
        }
        for &op in &self.formulas {
            let d = dependencies(op).0;
            if conditional.contains(&d) {
                // The branch might be skipped, so keep its invalidation
                // until a later unconditional refresh can prove it clean.
                self.ops.extend([Op::If(64 + d, true), op, Op::EndIf]);
            } else if needed.contains(&d) && self.dirty.remove(&d) {
                self.ops.push(op);
            }
        }
    }

    fn flush(&mut self) {
        let changed: Vec<_> = self
            .effects
            .iter()
            .copied()
            .filter(|(s, _)| self.dirty.contains(s))
            .collect();
        self.refresh(changed.iter().map(|&(s, _)| s).collect());
        for (s, d) in changed {
            self.ops.push(Op::Notify(s, d));
        }
    }
}

fn dependencies(op: Op) -> (usize, usize, usize, usize) {
    match op {
        Op::Product(d, a, _) | Op::Offset(d, a, _) | Op::Equal(d, a, _) => (d, a, a, a),
        Op::Sum(d, a, b) => (d, a, b, b),
        Op::Choose(d, a, b, c) => (d, a, b, c),
        _ => unreachable!("only formulas have dependencies"),
    }
}

pub struct Plan {
    pub ops: Vec<Op>,
    pub strings: BTreeMap<String, i64>,
    pub text_slots: BTreeSet<usize>,
}

pub fn parse(source: &str) -> R<Vec<Op>> {
    Ok(parse_plan(source)?.ops)
}

pub fn parse_plan(source: &str) -> R<Plan> {
    let mut text_slots = BTreeSet::new();
    if source.contains('\0') {
        return Err("NUL in source");
    }
    let normalized = normalize_lines(source);
    let tokens = lexer::lex(&normalized).map_err(|_| "lexical error")?;
    if tokens.len() > 2048 {
        return Err("token limit");
    }
    // Check numeric separators and the shared string escape subset at token spans,
    // using its one-based Unicode scalar positions and CRLF convention.
    let mut chars = normalized.chars().peekable();
    let (mut line, mut col) = (1, 1);
    for t in &tokens {
        if !matches!(t.tok, Int(_) | Str(_)) {
            continue;
        }
        while (line, col) < (t.pos.line, t.pos.col) {
            if chars.next().ok_or("invalid position")? == '\n' {
                line += 1;
                col = 1;
            } else {
                col += 1;
            }
        }
        if matches!(t.tok, Str(_)) {
            let quote = chars.next().ok_or("invalid string position")?;
            col += 1;
            loop {
                let ch = chars.next().ok_or("unterminated string")?;
                col += 1;
                if ch == quote {
                    break;
                }
                if ch == '\\' {
                    if !matches!(chars.next(), Some('n' | 'r' | 't' | '\\' | '"' | '\'')) {
                        return Err("unsupported reactive string escape");
                    }
                    col += 1;
                }
            }
            continue;
        }
        let mut length = 0;
        let mut separator = false;
        while let Some(&c) = chars.peek() {
            if !c.is_ascii_digit() && c != '_' {
                break;
            }
            if length == 64 || (c == '_' && separator) {
                return Err("invalid integer");
            }
            separator = c == '_';
            chars.next();
            length += 1;
            col += 1;
        }
        if length == 0 || separator {
            return Err("invalid integer");
        }
    }
    let mut p = Parser {
        strings: BTreeMap::new(),
        tokens: tokens
            .into_iter()
            .map(|t| t.tok)
            .collect::<Vec<_>>()
            .into_iter(),
    };
    let mut names = BTreeMap::<String, Binding>::new();
    // Declaration order is topological. Every leaf must have a direct
    // observer before mutation, so eager evaluation never visits dead nodes.
    let mut derived = BTreeSet::new();
    let mut pending = BTreeSet::new();
    let mut inputs = BTreeSet::new();
    let mut sinks = BTreeSet::new();
    let mut schedule = Schedule::default();
    let mut handles = BTreeMap::new();
    // One bit per declaration. Every scope owns itself and is linked to
    // all its ancestors. Only terminal effects may belong to a scope.
    let mut scopes = BTreeMap::<usize, u64>::new();
    let mut owners = [0u64; 64];
    let mut closed = 0u64;
    let mut depth = 0;
    p.take(&[
        id("pub"),
        id("fnc"),
        id("main"),
        LParen,
        RParen,
        Colon,
        id("int"),
        LBrace,
    ])?;
    loop {
        if schedule.ops.len() > 4096 {
            return Err("reactive expansion limit");
        }
        let first = p.next()?;
        if first == id("batch") && p.tokens.as_slice().first() == Some(&LParen) {
            if depth == 32 {
                return Err("batch nesting limit");
            }
            p.take(&[LParen, Pipe, Pipe, Arrow, LBrace])?;
            depth += 1;
            continue;
        }
        if depth > 0 {
            if first == RBrace {
                p.take(&[RParen, Semi])?;
                depth -= 1;
                if depth == 0 {
                    schedule.flush();
                }
                continue;
            }
            if first == id("return") || first == id("const") {
                return Err("batch requires synchronous mutations");
            }
        }
        if first == id("return") {
            let b = names.get(&p.name()?).ok_or("unknown result")?;
            if !b.read || b.payload != Payload::Int || !pending.is_empty() {
                return Err("unreadable result or unobserved computed");
            }
            p.take(&[Dot, id("get"), LParen, RParen, Semi, RBrace, Eof])?;
            schedule.refresh(BTreeSet::from([b.slot]));
            schedule.ops.push(Op::Return(b.slot));
            return Ok(Plan {
                ops: schedule.ops,
                strings: p.strings,
                text_slots,
            });
        }
        if first == id("const") {
            let key = p.name()?;
            let slot = names.len();
            if slot >= 64 || names.contains_key(&key) {
                return Err("duplicate or excessive locals");
            }
            let annotation = if p.tokens.as_slice().first() == Some(&Colon) {
                p.take(&[Colon])?;
                let kind = p.next()?;
                let payload = if kind == id("Effect") || kind == id("ReactiveScope") {
                    None
                } else {
                    Some(p.payload()?)
                };
                Some((kind, payload))
            } else {
                None
            };
            p.take(&[Assign])?;
            let mut b = Binding {
                slot,
                read: false,
                write: false,
                payload: Payload::Int,
            };
            let mut constructor = p.next()?;
            let mut owner = 0;
            if let Ident(ref name) = constructor {
                if let Some(mask) = names.get(name).and_then(|b| scopes.get(&b.slot)) {
                    if closed & mask != 0 {
                        return Err("scope already disposed");
                    }
                    owner = *mask;
                    p.take(&[Dot])?;
                    constructor = match p.next()? {
                        Ident(method) if method == "child" => id("ReactiveScope"),
                        Ident(method) if method == "effect" => id("Effect"),
                        _ => return Err("unsupported scope operation"),
                    };
                }
            }
            match constructor {
                Ident(s) if s == "ReactiveScope" => {
                    p.take(&[LParen])?;
                    scopes.insert(slot, owner | (1u64 << slot));
                }
                Ident(s) if s == "Signal" => {
                    b.payload = p.payload()?;
                    p.take(&[LParen])?;
                    if b.payload == Payload::Text {
                        text_slots.insert(slot);
                    }
                    schedule.ops.push(Op::Cell(slot, p.literal(b.payload)?));
                    b.read = true;
                    b.write = true;
                }
                Ident(s) if s == "Computed" && sinks.is_empty() => {
                    b.payload = p.payload()?;
                    p.take(&[LParen, Pipe, Pipe, Arrow])?;
                    if b.payload == Payload::Text {
                        return Err("unsupported computed string");
                    }
                    if b.payload == Payload::Bool {
                        let input = names.get(&p.name()?).ok_or("unknown predicate input")?;
                        let source = input.slot;
                        if !input.read || derived.contains(&source) {
                            return Err("predicate requires readable signal");
                        }
                        p.take(&[Dot])?;
                        // A closed projection leaves no guest reference or callback in the plan.
                        let borrowed = p.tokens.as_slice().first() == Some(&id("with_read"));
                        if borrowed {
                            p.take(&[id("with_read"), LParen, Pipe])?;
                            let parameter = p.name()?;
                            p.take(&[Pipe, Arrow, id(&parameter), id("eq")])?;
                        } else {
                            p.take(&[id("get"), LParen, RParen, id("eq")])?;
                        }
                        let literal = p.literal(input.payload)?;
                        if borrowed {
                            p.take(&[RParen])?;
                        }
                        inputs.insert(source);
                        schedule.define(slot, Op::Equal(slot, source, literal));
                    } else if p.tokens.as_slice().first() == Some(&LBrace) {
                        p.take(&[LBrace, id("if")])?;
                        let flag = p.read_slot(&names, Payload::Bool)?;
                        p.take(&[id("then"), id("return")])?;
                        let a = p.read_slot(&names, Payload::Int)?;
                        p.take(&[Semi, id("fi"), id("return")])?;
                        let b = p.read_slot(&names, Payload::Int)?;
                        p.take(&[Semi, RBrace])?;
                        for input in [flag, a, b] {
                            pending.remove(&input);
                        }
                        inputs.extend([flag, a, b]);
                        schedule.define(slot, Op::Choose(slot, flag, a, b));
                    } else if p.tokens.as_slice().get(2) == Some(&id("with_read")) {
                        let input = names.get(&p.name()?).ok_or("unknown projection input")?;
                        if !input.read
                            || input.payload != Payload::Int
                            || derived.contains(&input.slot)
                        {
                            return Err("projection requires readable integer signal");
                        }
                        p.take(&[Dot, id("with_read"), LParen, Pipe])?;
                        let parameter = p.name()?;
                        p.take(&[Pipe, Arrow, id(&parameter)])?;
                        let op = match p.next()? {
                            Plus => Op::Offset(slot, input.slot, p.number()?),
                            Star => Op::Product(slot, input.slot, p.number()?),
                            _ => return Err("expected scoped sum or product"),
                        };
                        p.take(&[RParen])?;
                        inputs.insert(input.slot);
                        schedule.define(slot, op);
                    } else {
                        let input = p.read_slot(&names, Payload::Int)?;
                        match p.next()? {
                            Star => schedule.define(slot, Op::Product(slot, input, p.number()?)),
                            Plus => {
                                let other = p.read_slot(&names, Payload::Int)?;
                                inputs.insert(other);
                                pending.remove(&other);
                                schedule.define(slot, Op::Sum(slot, input, other));
                            }
                            _ => return Err("expected product or sum"),
                        }
                        inputs.insert(input);
                        pending.remove(&input);
                    }
                    derived.insert(slot);
                    pending.insert(slot);
                    b.read = true;
                }
                Ident(s) if s == "Effect" => {
                    p.take(&[LParen, Pipe, Pipe, Arrow, LBrace])?;
                    let sink = names.get(&p.name()?).ok_or("unknown sink")?;
                    p.take(&[Dot, id("set"), LParen])?;
                    let src = names.get(&p.name()?).ok_or("unknown computation")?;

                    if !sink.write
                        || sink.payload != src.payload
                        || inputs.contains(&sink.slot)
                        || !derived.contains(&src.slot)
                        || !sinks.insert(sink.slot)
                    {
                        return Err("invalid effect or feedback");
                    }
                    p.take(&[Dot, id("get"), LParen, RParen, RParen, Semi, RBrace])?;
                    owners[sink.slot] = owner;
                    handles.insert(slot, sink.slot);
                    schedule.refresh(BTreeSet::from([src.slot]));
                    schedule.ops.push(Op::Observe(src.slot, sink.slot));
                    schedule.effects.push((src.slot, sink.slot));
                    pending.remove(&src.slot);
                }
                Ident(s) => {
                    b = *names.get(&s).ok_or("unknown view")?;
                    if !(b.read && b.write) {
                        return Err("cannot upgrade view");
                    }
                    p.take(&[Dot])?;
                    match p.next()? {
                        Ident(m) if m == "read_only" => b.write = false,
                        Ident(m) if m == "write_only" => b.read = false,
                        _ => return Err("invalid view"),
                    }
                    p.take(&[LParen])?;
                }
                _ => return Err("invalid constructor"),
            }
            p.take(&[RParen, Semi])?;
            if let Some((kind, payload)) = annotation {
                let actual = if scopes.contains_key(&slot) {
                    (id("ReactiveScope"), None)
                } else if handles.contains_key(&slot) {
                    (id("Effect"), None)
                } else {
                    let name = match (b.read, b.write) {
                        (true, true) => "Signal",
                        (true, false) if derived.contains(&b.slot) => "Computed",
                        (true, false) => "ReadSignal",
                        (false, true) => "WriteSignal",
                        _ => return Err("invalid binding"),
                    };
                    (id(name), Some(b.payload))
                };
                if (kind, payload) != actual {
                    return Err("reactive capability or payload mismatch");
                }
            }
            names.insert(key, b);
        } else if let Ident(key) = first {
            if !pending.is_empty() {
                return Err("write before computed observation");
            }
            let b = names.get(&key).ok_or("unknown target")?;
            if scopes.contains_key(&b.slot) {
                p.take(&[Dot, id("dispose"), LParen, RParen, Semi])?;
                closed |= 1u64 << b.slot;
                schedule.effects.retain(|&(_, d)| owners[d] & closed == 0);
                continue;
            }
            if let Some(&sink) = handles.get(&b.slot) {
                p.take(&[Dot, id("dispose"), LParen, RParen, Semi])?;
                schedule.effects.retain(|&(_, d)| d != sink);
                continue;
            }
            if !b.write {
                return Err("write denied");
            }
            p.take(&[Dot])?;
            let op = match p.next()? {
                Ident(m) if m == "set" => {
                    p.take(&[LParen])?;
                    "assign"
                }
                Ident(m) if m == "update" && b.read && b.payload == Payload::Int => {
                    p.take(&[LParen, Pipe])?;
                    let arg = p.name()?;
                    p.take(&[Pipe, Arrow, id(&arg), Plus])?;
                    "increase"
                }
                _ => return Err("unsupported mutation"),
            };
            let v = p.literal(b.payload)?;
            p.take(&[RParen, Semi])?;
            schedule.ops.push(if op == "assign" {
                Op::Assign(b.slot, v)
            } else {
                Op::Increase(b.slot, v)
            });
            schedule.invalidate(b.slot);
            if depth == 0 {
                schedule.flush();
            }
        } else {
            return Err("expected statement");
        }
    }
}

// Straight-line graphs have no escaping handles. Inline observed
// expressions after writes, forwarding only changed results to the sink.
// Identifiers and operators here are compiler-generated, never guest text.
pub fn scalar_body(source: &str) -> R<String> {
    let mut code = String::from("pub fnc main(): int {\n");
    for op in parse(source)? {
        match op {
            Op::Cell(d, v) => code += &format!("let int rx{d} = {v};\n"),
            Op::Equal(d, s, k) => {
                code += &format!("if rx{s} eq {k} then set rx{d} <- 1; else set rx{d} <- 0; fi\n")
            }
            Op::If(s, v) => code += &format!("if rx{s} eq {} then\n", i32::from(v)),
            Op::EndIf => code += "fi\n",
            Op::Offset(d, s, k) => code += &format!("set rx{d} <- rx{s} + {k};\n"),
            Op::Product(d, s, k) => code += &format!("set rx{d} <- rx{s} * {k};\n"),
            Op::Sum(d, a, b) => code += &format!("set rx{d} <- rx{a} + rx{b};\n"),
            Op::Choose(d, f, a, b) => {
                code +=
                    &format!("if rx{f} eq 1 then set rx{d} <- rx{a}; else set rx{d} <- rx{b}; fi\n")
            }
            Op::Observe(s, d) => {
                code += &format!("set rx{d} <- rx{s};\nlet int previous{d} = rx{s};\n")
            }
            Op::Notify(s, d) => code += &format!(
                "if previous{d} neq rx{s} then set previous{d} <- rx{s}; set rx{d} <- rx{s}; fi\n"
            ),
            Op::Assign(d, v) | Op::Increase(d, v) => {
                let rhs = if matches!(op, Op::Increase(..)) {
                    format!("rx{d} + {v}")
                } else {
                    v.to_string()
                };
                code += &format!("set rx{d} <- {rhs};\n");
            }
            Op::Return(d) => code += &format!("return rx{d};\n}}"),
        }
        if code.len() > 65536 {
            return Err("reactive expansion limit");
        }
    }
    Ok(code)
}
