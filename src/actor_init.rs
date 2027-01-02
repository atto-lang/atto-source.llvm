//! Elaborate one initialized scalar actor into typed functions. Caller
//! expressions stay in token order and go through the normal type checker.
//! Only the generated spawn helpers and startup dispatcher need a new ABI.
use atto_compiler::{
    diag::{Diagnostic, Pos},
    lexer::{lex, Tok, Token},
    target_syntax::{is_state_intrinsic, state_callback_mode},
};
use Tok::*;
const PREFIX: &str = "attoInternalInit";
/// Parameters of generated helpers, for the starting values in declared order.
const SLOT: &str = "attoInternalInitSlot";

/// The function that stands for one `spawn Actor() with { ... }`.
pub fn is_spawn_helper(name: &str) -> bool {
    name.strip_prefix(PREFIX).is_some_and(|n| n.starts_with("Site"))
}
pub struct Plan {
    pub slots: usize,
    pub order: Vec<Vec<usize>>,
}
impl Plan {
    pub fn start(&self) -> String {
        format!("{PREFIX}Start")
    }
    pub fn site(&self, name: &str) -> Option<&[usize]> {
        let i = name
            .strip_prefix(PREFIX)?
            .strip_prefix("Site")?
            .parse::<usize>()
            .ok()?;
        self.order.get(i).map(Vec::as_slice)
    }
}
type R<T> = Result<T, Diagnostic>;
struct Cursor<'a> {
    t: &'a [Token],
    i: usize,
}
impl Cursor<'_> {
    fn err(&self, code: &'static str) -> Diagnostic {
        Diagnostic::new(
            self.t[self.i.min(self.t.len() - 1)].pos,
            code,
            "invalid or unsupported integer actor startup",
        )
    }
    fn at(&self, t: &Tok) -> bool {
        self.t.get(self.i).is_some_and(|x| x.tok == *t)
    }
    fn eat(&mut self, t: Tok) -> bool {
        if self.at(&t) {
            self.i += 1;
            true
        } else {
            false
        }
    }
    fn need(&mut self, t: Tok) -> R<()> {
        if self.eat(t) {
            Ok(())
        } else {
            Err(self.err("E_INIT_SCHEMA"))
        }
    }
    fn word(&mut self, w: &str) -> R<()> {
        self.need(id(w))
    }
    fn name(&mut self) -> R<String> {
        if let Some(Token { tok: Ident(w), .. }) = self.t.get(self.i) {
            if !matches!(
                w.as_str(),
                "self"
                    | "int"
                    | "actor"
                    | "true"
                    | "false"
                    | "let"
                    | "val"
                    | "const"
                    | "return"
                    | "spawn"
                    | "end"
                    | "mail"
                    | "fnc"
                    | "void"
                    | "define"
                    | "as"
                    | "if"
                    | "do"
                    | "fi"
            ) {
                self.i += 1;
                return Ok(w.clone());
            }
        }
        Err(self.err("E_INIT_SCHEMA"))
    }
}
fn id(w: &str) -> Tok {
    Ident(w.to_owned())
}
/// Opens `self.handle_state(critical-… |s| ->`. Actor fields are sealed, so a
/// direct `self.field` is refused here and in `receive`.
fn state_callback(c: &mut Cursor, field: &str, outer: &str) -> R<(String, bool)> {
    c.word("self")?;
    c.need(Dot)?;
    if c.at(&id(field)) {
        return Err(c.err("E_SEALED"));
    }
    if !matches!(c.t.get(c.i).map(|t| &t.tok), Some(Ident(w)) if is_state_intrinsic(w)) {
        return Err(c.err("E_INIT_SCHEMA"));
    }
    let (write, next) = state_callback_mode(c.t, c.i + 1)?;
    c.i = next;
    c.need(Pipe)?;
    let binder = c.name()?;
    if binder == outer || binder == "_" || is_state_intrinsic(&binder) {
        return Err(c.err("E_SEALED"));
    }
    c.need(Pipe)?;
    c.need(Arrow)?;
    Ok((binder, write))
}
/// Copies `receive` up to the actor's `end`. Each state callback is checked and
/// passed on as a `handle_state` guard, the only way the typed checker lets an
/// actor reach its fields. `receive` runs only on the actor's own worker, one
/// mail at a time, so the access needs no lock.
fn receive_body(c: &mut Cursor, field: &str, out: &mut Vec<Token>) -> R<()> {
    let t = c.t;
    let Some(Ident(mail)) = t.get(c.i + 6).map(|x| &x.tok) else {
        return Err(c.err("E_INIT_SCHEMA"));
    };
    let mut braces = 0usize;
    while braces > 0 || !c.at(&id("end")) {
        match t[c.i].tok {
            LBrace => braces += 1,
            RBrace if braces == 0 => return Err(c.err("E_INIT_SCHEMA")),
            RBrace => braces -= 1,
            Eof => return Err(c.err("E_INIT_SCHEMA")),
            _ if c.at(&id("take_init")) => return Err(c.err("E_INIT_TAKE")),
            _ => {}
        }
        let state = c.at(&id("self")) && t[c.i + 1].tok == Dot
            && matches!(&t[c.i + 2].tok, Ident(w) if w == field || is_state_intrinsic(w));
        if !state {
            out.push(t[c.i].clone());
            c.i += 1;
            continue;
        }
        let statement = matches!(t[c.i - 1].tok, LBrace | RBrace | Semi)
            || t[c.i - 1].tok == id("do") || t[c.i - 1].tok == id("fi");
        let pos = t[c.i].pos;
        let (binder, write) = state_callback(c, field, mail)?;
        if write && !statement {
            return Err(c.err("E_SEALED"));
        }
        out.extend(state_guard(write, &binder, pos)?);
        if write {
            out.push(t[c.i].clone());
            c.need(LBrace)?;
        }
        let close = if write { RBrace } else { RParen };
        let mut depth = 0usize;
        while depth > 0 || !c.at(&close) {
            match &t[c.i].tok {
                LParen => depth += 1,
                RParen if depth > 0 => depth -= 1,
                RParen | LBrace | RBrace | Eof => return Err(c.err("E_SEALED")),
                Assign | PlusAssign | PlusPlus | MinusMinus | Semi if !write => {
                    return Err(c.err("E_READONLY"))
                }
                Ident(w) if *w == binder => {
                    if t[c.i + 1].tok != Dot || t[c.i + 2].tok != id(field) {
                        return Err(c.err("E_ESCAPE"));
                    }
                }
                // No nested access, effect or call while the state is open.
                Ident(w) if w == "self" || w == "spawn" || w == "await"
                    || t[c.i + 1].tok == LParen => return Err(c.err("E_BORROW")),
                _ => {}
            }
            out.push(t[c.i].clone());
            c.i += 1;
        }
        out.push(t[c.i].clone());
        c.i += 1;
        if write {
            out.extend(generated(");", pos)?);
            c.need(RParen)?;
            c.need(Semi)?;
        }
    }
    Ok(())
}
/// The opening of a guard, in the one spelling the typed parser reads.
pub fn state_guard(write: bool, binder: &str, pos: Pos) -> R<Vec<Token>> {
    let mode = if write { "write" } else { "read" };
    generated(&format!("self.handle_state(critical-{mode} |{binder}| ->"), pos)
}
/// Tokens that stand for the source at `pos`: diagnostics and debug sites name that line.
fn generated(text: &str, pos: Pos) -> R<Vec<Token>> {
    let mut t = lex(text)?;
    t.pop();
    for token in &mut t {
        // The parser compares columns to see that `critical-read` has no spaces.
        token.pos = Pos { line: pos.line, col: pos.col + token.pos.col - 1 };
        // No source can spell '$', and debug sites do not list such names.
        if let Ident(name) = &mut token.tok {
            if name.starts_with(SLOT) {
                name.insert(0, '$');
            }
        }
    }
    Ok(t)
}
pub fn lower(tokens: &mut Vec<Token>) -> R<Option<Plan>> {
    if tokens.len() < 6
        || tokens[0].tok != id("define")
        || tokens[1].tok != id("actor")
        || tokens[3].tok != id("as")
        || tokens[4].tok != id("init")
        || tokens[5].tok != LBrace
    {
        return Ok(None);
    }
    let mut c = Cursor { t: tokens, i: 2 };
    if tokens
        .iter()
        .any(|t| matches!(&t.tok,Ident(w) if w.starts_with(PREFIX)))
    {
        return Err(c.err("E_INIT_RESERVED"));
    }
    let actor = c.name()?;
    let mut out = tokens[..4].to_vec();
    c.i = 6;
    let mut keys = Vec::new();
    while !c.eat(RBrace) {
        if !c.eat(id("int")) {
            return Err(c.err("E_INIT_TYPE"));
        }
        let key = c.name()?;
        if keys.contains(&key) {
            return Err(c.err("E_INIT_DUPLICATE"));
        }
        if keys.len() == 32 {
            return Err(c.err("E_INIT_LIMIT"));
        }
        keys.push(key);
        c.need(Semi)?;
    }
    if keys.is_empty() {
        return Err(c.err("E_INIT_SCHEMA"));
    }
    let mut plan = Plan {
        slots: keys.len(),
        order: vec![],
    };
    if c.at(&id("let")) || c.at(&id("val")) {
        return Err(Diagnostic::new(
            tokens[c.i].pos,
            "E_ACTOR_FIELD",
            "an actor keeps its fields in a state block: state { let int count = 0; }",
        ));
    }
    let field_start = c.i;
    c.word("state")?;
    c.need(LBrace)?;
    c.word("let")?;
    c.word("int")?;
    let field = c.name()?;
    out.extend_from_slice(&tokens[field_start..c.i]);
    out.extend(generated("= 0; }", tokens[field_start].pos)?);
    c.need(Semi)?;
    c.need(RBrace)?;
    for t in [id("on_start"), LParen, RParen, Colon, id("void"), LBrace] {
        if !c.eat(t) {
            return Err(c.err("E_INIT_TAKE"));
        }
    }
    if !c.eat(id("const")) && !c.eat(id("val")) {
        return Err(c.err("E_INIT_TAKE"));
    }
    let data = c.name()?;
    for t in [
        Assign,
        id("self"),
        Dot,
        id("take_init"),
        LParen,
        RParen,
        Semi,
    ] {
        if !c.eat(t) {
            return Err(c.err("E_INIT_TAKE"));
        }
    }
    let start = tokens[c.i].pos;
    let (binder, write) = state_callback(&mut c, &field, &data)?;
    if !write {
        return Err(c.err("E_READONLY"));
    }
    c.need(LBrace)?;
    c.word(&binder)?;
    c.need(Dot)?;
    c.word(&field)?;
    c.need(Assign)?;
    let params = (0..keys.len())
        .map(|i| format!("int {SLOT}{i}"))
        .collect::<Vec<_>>()
        .join(",");
    let mut helpers = generated(&format!("fnc {}({params}): int {{ return", plan.start()), start)?;
    // Keep arithmetic in the checked frontend. Only schema projections
    // become parameter names, so the helper cannot capture parent locals.
    while !c.eat(Semi) {
        if c.eat(id(&data)) {
            c.need(Dot)?;
            let key = c.name()?;
            let slot = keys
                .iter()
                .position(|k| k == &key)
                .ok_or_else(|| c.err("E_INIT_UNKNOWN"))?;
            helpers.extend(generated(&format!("{SLOT}{slot}"), start)?);
        } else if matches!(
            tokens[c.i].tok,
            Int(_) | Plus | Minus | Star | LParen | RParen
        ) {
            helpers.push(tokens[c.i].clone());
            c.i += 1;
        } else {
            return Err(c.err("E_INIT_TYPE"));
        }
    }
    helpers.extend(generated("; }", start)?);
    for t in [RBrace, RParen, Semi] {
        c.need(t)?;
    }
    c.word("return")?;
    c.need(Semi)?;
    c.need(RBrace)?;
    if !c.at(&id("receive")) || !tokens.get(c.i + 4).is_some_and(|t| t.tok == id("int")) {
        return Err(c.err("E_INIT_SCHEMA"));
    }
    receive_body(&mut c, &field, &mut out)?;
    // An actor cannot use a generated helper to escape the existing
    // prohibition on nested spawning. Only admit sites in the entry body.
    let mut main_body = false;
    let mut braces = 0usize;
    while c.i < tokens.len() - 1 {
        if c.at(&id("take_init")) {
            return Err(c.err("E_INIT_TAKE"));
        }
        if braces == 0
            && c.at(&id("pub"))
            && tokens.get(c.i + 1).is_some_and(|t| t.tok == id("fnc"))
            && tokens.get(c.i + 2).is_some_and(|t| t.tok == id("main"))
        {
            main_body = true;
        }
        if c.at(&LBrace) {
            braces += 1;
        }
        if c.at(&RBrace) {
            braces = braces.saturating_sub(1);
            if braces == 0 {
                main_body = false;
            }
        }
        // Infer the actor type for the short immutable spawn binding.
        if main_body
            && braces > 0
            && c.at(&id("const"))
            && tokens.get(c.i + 1).is_some_and(|t| t.tok == id("ActorRef"))
            && tokens
                .get(c.i + 2)
                .is_some_and(|t| matches!(t.tok, Ident(_)))
            && tokens.get(c.i + 3).is_some_and(|t| t.tok == Assign)
            && tokens.get(c.i + 4).is_some_and(|t| t.tok == id("spawn"))
        {
            out.extend(generated("val", tokens[c.i].pos)?);
            c.i += 2;
            continue;
        }
        let spawn = tokens[c.i].pos;
        if !c.eat(id("spawn")) {
            out.push(tokens[c.i].clone());
            c.i += 1;
            continue;
        }
        if !main_body || braces == 0 {
            return Err(c.err("E_INIT_PROFILE"));
        }
        c.word(&actor)?;
        c.need(LParen)?;
        c.need(RParen)?;
        if !c.eat(id("with")) {
            return Err(c.err("E_INIT_MISSING"));
        }
        c.need(LBrace)?;
        c.word("init")?;
        c.need(LBrace)?;
        let name = format!("{PREFIX}Site{}", plan.order.len());
        out.extend(generated(&format!("{name}("), spawn)?);
        let mut order = vec![];
        while !c.eat(RBrace) {
            let key = c.name()?;
            let slot = keys
                .iter()
                .position(|k| k == &key)
                .ok_or_else(|| c.err("E_INIT_UNKNOWN"))?;
            if order.contains(&slot) {
                return Err(c.err("E_SPAWN_OPTION_DUPLICATE"));
            }
            if !order.is_empty() {
                out.extend(generated(",", spawn)?);
            }
            order.push(slot);
            c.need(Assign)?;
            let begin = c.i;
            let mut depth = 0;
            while !c.at(&Semi) {
                let t = tokens.get(c.i).ok_or_else(|| c.err("E_INIT_TYPE"))?;
                match &t.tok {
                    LParen => depth += 1,
                    RParen if depth > 0 => depth -= 1,
                    RParen | LBrace | RBrace | Eof => return Err(c.err("E_INIT_TYPE")),
                    Comma if depth == 0 => return Err(c.err("E_INIT_TYPE")),
                    Ident(w) if w == "spawn" || w == "take_init" => {
                        return Err(c.err("E_INIT_TYPE"))
                    }
                    _ => {}
                }
                c.i += 1;
            }
            if c.i == begin || depth != 0 {
                return Err(c.err("E_INIT_TYPE"));
            }
            out.extend_from_slice(&tokens[begin..c.i]);
            c.i += 1;
        }
        if order.len() != keys.len() {
            return Err(c.err("E_INIT_MISSING"));
        }
        c.need(RBrace)?;
        out.extend(generated(")", spawn)?);
        helpers.extend(generated(&format!(
            "fnc {name}({params}): ActorRef<{actor}> {{return spawn {actor}();}}"
        ), spawn)?);
        plan.order.push(order);
        if helpers.len() > 32768 {
            return Err(c.err("E_INIT_LIMIT"));
        }
    }
    if plan.order.is_empty() {
        return Err(c.err("E_INIT_MISSING"));
    }
    out.extend(helpers);
    out.push(tokens.last().unwrap().clone());
    if out.len() > 32768 {
        return Err(c.err("E_INIT_LIMIT"));
    }
    *tokens = out;
    Ok(Some(plan))
}

#[cfg(test)]
mod tests {
    use super::*;

    const SOURCE: &str = include_str!("../compiler/actor-init/native.atto");
    const FIELD: &str = "state { let int total; }";

    #[test]
    fn startup_state_is_declared_in_a_state_block() {
        let mut tokens = lex(SOURCE).unwrap();
        let plan = lower(&mut tokens).unwrap().unwrap();
        assert_eq!(plan.slots, 2);
        let block = generated("state { let int total = 0; }", Pos::default()).unwrap();
        assert!(tokens
            .windows(block.len())
            .any(|part| part.iter().zip(&block).all(|(a, b)| a.tok == b.tok)));
    }

    #[test]
    fn startup_refuses_a_plain_field() {
        assert!(SOURCE.contains(FIELD));
        for plain in ["let int total;", "val int total;"] {
            let mut tokens = lex(&SOURCE.replace(FIELD, plain)).unwrap();
            assert_eq!(lower(&mut tokens).err().unwrap().code, "E_ACTOR_FIELD");
        }
    }
}
