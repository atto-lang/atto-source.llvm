//! Initial executable contextual specialization profile.
//! One source-local nominal class, one public contextual static method, one
//! Copy scalar context (int/bool), and straight-line main. Lower to ordinary
//! checked static dispatch and immutable locals. No capability capture yet.
use crate::diag::Diagnostic;
use crate::lexer::{Tok, Token, MAX_TOKENS};
use std::collections::BTreeMap;
//! to eight Copy scalar contexts (int/bool), and straight-line main. Lower to ordinary
//! checked scalar function dispatch and immutable locals. No capability capture yet.
use crate::diag::Diagnostic;
use crate::lexer::{Tok, Token, MAX_TOKENS};
use std::collections::BTreeMap;
use crate::contextual_ir::{BindContext, ContextSchema};
use crate::ast::Type;

const PREFIX: &str = "_atto_context_v1_";
fn word(t: &Token) -> Option<&str> { if let Tok::Ident(s) = &t.tok { Some(s) } else { None } }
fn w(t: &[Token], i: usize) -> Option<&str> { t.get(i).and_then(word) }
fn is(t: &[Token], i: usize, k: Tok) -> bool { t.get(i).is_some_and(|x| x.tok == k) }
fn err(t: &Token, msg: &str) -> Diagnostic { Diagnostic::new(t.pos, "E_CONTEXT_PROFILE", msg) }
fn token(t: &Token, tok: Tok) -> Token { Token { tok, pos: t.pos } }
fn ident(t: &Token, s: &str) -> Token { token(t, Tok::Ident(s.into())) }
fn pair(t: &[Token], i: usize, open: Tok, close: Tok) -> Result<usize, Diagnostic> {
    if !is(t, i, open.clone()) { return Err(err(&t[i.min(t.len()-1)], "expected contextual delimiter")); }
    let mut d = 0;
    for (j, x) in t.iter().enumerate().skip(i) {
        if x.tok == open { d += 1; }
        if x.tok == close { d -= 1; if d == 0 { return Ok(j); } }
    }
    Err(err(&t[i], "unclosed contextual delimiter"))
}
pub fn present(t: &[Token]) -> bool {
    // The existing callable body separator also accepts `-> int :: (expr) end`.
    // Activate this bounded lowerer only for a contextual declaration; ordinary
    // callable bodies must remain on the original parser path.
    t.windows(4).any(|x| word(&x[0]) == Some("fnc")
        && word(&x[1]).is_some() && x[2].tok == Tok::ColonColon
        && x[3].tok == Tok::LParen)
}
fn plain(t: &[Token], owner: &str, aliases: &BTreeMap<String,String>, anchor: &Token, context: bool) -> Result<(), Diagnostic> {
    if context && t.is_empty() { return Err(err(anchor, "exactly one context expression is required")); }
    // Track delimiter kind as well as depth before splicing context tokens
    // into a different argument list. A mismatched close cannot hide a comma.
// Split only at top-level commas, preserving source order and nested calls.
fn split_context<'a>(t: &'a [Token], anchor: &Token) -> Result<Vec<&'a [Token]>, Diagnostic> {
    let mut parts = Vec::new();
    let mut stack = Vec::new();
    let mut start = 0;
    for (i, x) in t.iter().enumerate() {
        match x.tok {
            Tok::LParen => stack.push(Tok::RParen),
            Tok::LBracket => stack.push(Tok::RBracket),
            Tok::RParen | Tok::RBracket => {
                if stack.pop().as_ref() != Some(&x.tok) {
                    return Err(err(x, "mismatched contextual delimiter"));
                }
            }
            Tok::Comma if stack.is_empty() => {
                if i == start { return Err(err(x, "empty context argument")); }
                if parts.len() >= 7 { return Err(err(x, "context arity limit (8)")); }
                parts.push(&t[start..i]);
                start = i+1;
            }
            _ => {}
        }
    }
    if !stack.is_empty() || start == t.len() {
        return Err(err(anchor, "empty or unclosed context argument"));
    }
    parts.push(&t[start..]);
    if parts.len() > 8 { return Err(err(anchor, "context arity limit (8)")); }
    Ok(parts)
}

fn plain(t: &[Token], owner: &str, aliases: &BTreeMap<String,Vec<String>>, anchor: &Token, context: bool) -> Result<(), Diagnostic> {
    if context && t.is_empty() { return Err(err(anchor, "exactly one context expression is required")); }
    let mut delimiters = Vec::new();
    for x in t {
        if word(x).is_some_and(|s| s == owner || aliases.contains_key(s)) ||
            matches!(x.tok, Tok::ColonColon | Tok::LBrace | Tok::RBrace | Tok::Pipe | Tok::Semi) {
            return Err(err(x, "nested contextual binding/call or capture is outside scalar profile"));
        }
        match x.tok {
            Tok::LParen => delimiters.push(Tok::RParen),
            Tok::LBracket => delimiters.push(Tok::RBracket),
            Tok::RParen | Tok::RBracket => {
                if delimiters.pop().as_ref() != Some(&x.tok) {
                    return Err(err(x, "mismatched contextual expression delimiter"));
                }
            }
            Tok::Comma | Tok::Assign if context && delimiters.is_empty() => return Err(err(x, "one positional context expression required")),
            _ => {}
        }
    }
    if !delimiters.is_empty() {
        return Err(err(anchor, "unclosed contextual expression delimiter"));
    }
    Ok(())
}

pub fn lower(t: Vec<Token>) -> Result<Vec<Token>, Diagnostic> {
fn plan_capture<'a>(schema: &ContextSchema<'_>, parts: Vec<&'a [Token]>, anchor: &Token) -> Result<BindContext<&'a [Token]>, Diagnostic> {
    let mut actuals = Vec::with_capacity(parts.len());
    for part in parts {
        if is(part,1,Tok::Assign) {
            let key=w(part,0).ok_or_else(||err(anchor,"named context key required"))?;
            actuals.push((Some(key),&part[2..]));
        } else { actuals.push((None,part)); }
    }
    schema.bind(actuals).map_err(|msg|err(anchor,msg))
}

pub fn lower(t: Vec<Token>) -> Result<Vec<Token>, Diagnostic> {
    lower_with_limit(t, MAX_TOKENS)
}

// Account for both output buffers before cloning an expanded chunk.
fn check_budget(out: usize, variants: usize, extra: usize, limit: usize, anchor: &Token) -> Result<(), Diagnostic> {
    if out.checked_add(variants).and_then(|n| n.checked_add(extra)).is_some_and(|n| n <= limit) {
        Ok(())
    } else {
        Err(err(anchor, "contextual lowering token budget exceeded"))
    }
}

fn lower_with_limit(t: Vec<Token>, limit: usize) -> Result<Vec<Token>, Diagnostic> {
    if !present(&t) { return Ok(t); }
    let bad = |i: usize, msg: &str| err(&t[i.min(t.len()-1)], msg);
    if t.iter().any(|x| word(x).is_some_and(|s| s.starts_with(PREFIX))) {
        return Err(bad(0, "reserved compiler contextual name"));
    }
    // Deliberately admit one complete, source-local profile rather than
    // rewrite ambiguous names across modules, scopes or imported declarations.
    if w(&t,0) != Some("define") || w(&t,1) != Some("class") || w(&t,3) != Some("as")
        || w(&t,4) != Some("pub") || w(&t,5) != Some("static") || w(&t,6) != Some("fnc")
        || !is(&t,8,Tok::ColonColon) {
        return Err(bad(0, "contextual scalar profile requires one class with a public static contextual method"));
    }
    let owner = w(&t,2).ok_or_else(|| bad(2,"nominal owner required"))?;
    let member = w(&t,7).ok_or_else(|| bad(7,"method name required"))?;
    if crate::parser::is_reserved(owner) || crate::parser::is_reserved(member) || matches!(member, "new" | "make") {
        return Err(bad(7,"invalid contextual owner or member name"));
    }
    let ctx_end = pair(&t,9,Tok::LParen,Tok::RParen)?;
    if ctx_end != 12 || !matches!(w(&t,10),Some("int" | "bool")) || w(&t,11).is_none() {
        return Err(bad(9,"only one typed Copy scalar context parameter (int or bool) is implemented"));
    }
    let ctx_type = w(&t,10).unwrap();
    let ctx_name = w(&t,11).unwrap();
    if crate::parser::is_reserved(ctx_name) || ctx_name == owner { return Err(bad(11,"invalid context parameter")); }
    let params_end = pair(&t,13,Tok::LParen,Tok::RParen)?;
    let mut schema = Vec::new();
    for decl in split_context(&t[10..ctx_end], &t[9])? {
        if decl.len() != 2 || !matches!(word(&decl[0]), Some("int" | "bool")) {
            return Err(err(&decl[0], "context parameters must be typed Copy scalars (int or bool)"));
        }
        let ty = word(&decl[0]).unwrap();
        let name = word(&decl[1]).ok_or_else(|| err(&decl[1], "context parameter name required"))?;
        if crate::parser::is_reserved(name) || name == owner || schema.iter().any(|&(_, n)| n == name) {
            return Err(err(&decl[1], "invalid or duplicate context parameter"));
        }
        schema.push((if ty=="int" { Type::Int } else { Type::Bool }, name));
    }
    let schema=ContextSchema::new(owner,member,schema).map_err(|msg|bad(7,msg))?;
    let params_at = ctx_end + 1;
    let params_end = pair(&t,params_at,Tok::LParen,Tok::RParen)?;
    let body_at = params_end + 3;
    if !(is(&t,params_end+1,Tok::Arrow) || is(&t,params_end+1,Tok::Colon))
        || !matches!(w(&t,params_end+2),Some("int" | "bool")) {
        return Err(bad(params_end,"explicit scalar result required"));
    }
    let body_end = pair(&t,body_at,Tok::LBrace,Tok::RBrace)?;
    if w(&t,body_end+1) != Some("end") || w(&t,body_end+2) != Some("fnc") || w(&t,body_end+3) != Some("main")
        || !is(&t,body_end+4,Tok::LParen) || !is(&t,body_end+5,Tok::RParen)
        || !(is(&t,body_end+6,Tok::Arrow) || is(&t,body_end+6,Tok::Colon))
        || w(&t,body_end+7) != Some("int") {
        return Err(bad(body_end,"contextual scalar profile requires class end followed by fnc main() -> int"));
    }
    let main_at = body_end+8;
    let main_end = pair(&t,main_at,Tok::LBrace,Tok::RBrace)?;
    if main_end+2 != t.len() || !is(&t,main_end+1,Tok::Eof) {
        return Err(bad(main_end,"additional declarations are not admitted in this contextual profile"));
    }
    // Neither the method body nor ordinary parameters may reference the
    // original owner; recursive or qualified contextual dispatch is not yet supported.
    if t[13..=body_end].iter().any(|x| word(x)==Some(owner) || x.tok==Tok::ColonColon) {
        return Err(bad(13,"contextual member body must not rebind or recursively specialize owner"));
    }
    let lowered = format!("{PREFIX}method");
    let mut out = t[..7].to_vec();
    out.push(ident(&t[7],&lowered));
    out.push(t[13].clone());
    out.extend_from_slice(&t[10..12]);
    if params_end != 14 { out.push(token(&t[13],Tok::Comma)); }
    out.extend_from_slice(&t[14..=main_at]);
    let mut aliases = BTreeMap::<String,String>::new();
    let mut i = main_at+1;
    while i < main_end {
        let x = &t[i];
    if t[params_at..=body_end].iter().any(|x| word(x).is_some_and(|s| s==owner || matches!(s, "self" | "super")) || x.tok==Tok::ColonColon) {
        return Err(bad(params_at,"contextual member body must not rebind or recursively specialize owner"));
    }
    let lowered = format!("{PREFIX}method");
    // Retaining a class declaration activates the ordinary compiler heap.
    // This closed profile has no instance or first-class owner value.
    let mut out = vec![t[6].clone()];
    out.push(ident(&t[7],&lowered));
    out.push(t[params_at].clone());
    out.extend_from_slice(&t[10..ctx_end]);
    if params_end != params_at + 1 { out.push(token(&t[params_at],Tok::Comma)); }
    out.extend_from_slice(&t[params_at+1..=body_end]);
    // Specialized private signatures accept evaluated actuals in lexical order.
    let member_end=out.len();
    out.extend_from_slice(&t[body_end+2..=main_at]);
    check_budget(out.len(), 0, 0, limit, &t[0])?;
    let mut variants=BTreeMap::<Vec<usize>,String>::new();
    let mut variant_tokens=Vec::new();
    let mut aliases = BTreeMap::<String,Vec<String>>::new();
    let mut i = main_at+1;
    let mut main_return_seen = false;
    let mut writable = std::collections::BTreeSet::<String>::new();
    while i < main_end {
        let x = &t[i];
        if word(x)==Some("return") { main_return_seen = true; }
        if matches!(x.tok, Tok::LBrace | Tok::RBrace | Tok::Pipe)
            || word(x).is_some_and(|s| matches!(s,"if"|"for"|"while"|"loop"|"do"|"match"|"switch"|"try"|"defer"|"recover"|"select"|"fnc"|"generator"|"block"|"then"|"else"|"end"|"async"|"suspend"|"using")) {
            return Err(bad(i,"nested scopes and control flow are outside contextual scalar profile"));
        }
        // Explicit set is a standalone reassignment of an existing scalar let.
        // Only the already checked legacy assignment lowering is reused.
        let boundary = i==main_at+1 || is(&t,i-1,Tok::Semi);
        if boundary && w(&t,i)==Some("let") && is(&t,i+2,Tok::Assign) {
            let name=w(&t,i+1).ok_or_else(|| bad(i,"scalar let name required"))?;
            if aliases.contains_key(name) || name==owner { return Err(bad(i,"scalar let conflicts with contextual binding")); }
            writable.insert(name.into());
        }
        if boundary && w(&t,i)==Some("set") {
            let name=w(&t,i+1).ok_or_else(|| bad(i,"set target required"))?;
            if main_return_seen || !writable.contains(name) || aliases.contains_key(name) || !is(&t,i+2,Tok::Assign) {
                return Err(bad(i,"set requires an existing writable scalar binding"));
            }
            i+=1; continue;
        }
        // Immutable stored binding. The source alias has no scalar value
        // representation; only its generated, typed capture slot does.
        if w(&t,i)==Some("const") && is(&t,i+2,Tok::Assign) && w(&t,i+3)==Some(owner)
            && is(&t,i+4,Tok::ColonColon) && is(&t,i+5,Tok::LParen) {
            let end = pair(&t,i+5,Tok::LParen,Tok::RParen)?;
            if is(&t,end+1,Tok::Semi) {
                if main_return_seen { return Err(bad(i,"context binding cannot follow terminating return")); }
                let name = w(&t,i+1).ok_or_else(|| bad(i,"context binding name required"))?;
                if crate::parser::is_reserved(name) || name==owner || aliases.contains_key(name)
                    || t[main_at+1..i].iter().any(|q| word(q)==Some(name)) {
                    return Err(bad(i,"context binding conflicts with a prior source name"));
                }
                if i!=main_at+1 && !is(&t,i-1,Tok::Semi) { return Err(bad(i,"context binding must be a standalone statement")); }
                plain(&t[i+6..end],owner,&aliases,x,true)?;
                if t[i+6..end].iter().any(|q| word(q)==Some(name)) { return Err(bad(i,"self-referencing contextual binding")); }
                if aliases.len()>=64 { return Err(bad(i,"context binding limit (64)")); }
                let slot = format!("{PREFIX}slot_{}",aliases.len());
                out.extend([x.clone(),ident(&t[i+1],&slot),token(x,Tok::Colon),ident(x,ctx_type),t[i+2].clone()]);
                out.extend_from_slice(&t[i+6..end]);
                out.push(t[end+1].clone());
                aliases.insert(name.into(),slot);
                i=end+2; continue;
            }
        }
                let parts = split_context(&t[i+6..end], x)?;
                if parts.len() != schema.len() { return Err(bad(i, "context arity mismatch")); }
                if t[i+6..end].iter().any(|q| word(q)==Some(name)) { return Err(bad(i,"self-referencing contextual binding")); }
                if aliases.len()>=64 { return Err(bad(i,"context binding limit (64)")); }
                let plan=plan_capture(&schema,parts,x)?;
                let mut slots = vec![String::new();schema.len()];
                for (j, ty, value) in plan.into_entries() {
                    plain(value,owner,&aliases,x,true)?;
                    let slot = format!("{PREFIX}slot_{}_{}",aliases.len(),j);
                    check_budget(out.len(), variant_tokens.len(), 6 + value.len(), limit, x)?;
                    out.extend([x.clone(),ident(&t[i+1],&slot),token(x,Tok::Colon),ident(x,ty.name()),t[i+2].clone()]);
                    out.extend_from_slice(value);
                    out.push(t[end+1].clone());
                    slots[j]=slot;
                }
                aliases.insert(name.into(),slots);
                i=end+2; continue;
            }
        }
        // Copying this closed scalar-only binding preserves the captured
        // immutable values. No context expression is re-evaluated and no
        // new runtime storage is required. Resource captures remain denied.
        if w(&t,i)==Some("const") && is(&t,i+2,Tok::Assign) && is(&t,i+4,Tok::Semi) {
            if main_return_seen && w(&t,i+3).is_some_and(|name| aliases.contains_key(name)) {
                return Err(bad(i,"context alias cannot follow terminating return"));
            }
            if let Some(slots) = w(&t,i+3).and_then(|name| aliases.get(name)).cloned() {
                let name = w(&t,i+1).ok_or_else(|| bad(i,"context alias name required"))?;
                if crate::parser::is_reserved(name) || name==owner || aliases.contains_key(name)
                    || t[main_at+1..i].iter().any(|q| word(q)==Some(name)) {
                    return Err(bad(i,"context alias conflicts with a prior source name"));
                }
                if aliases.len()>=64 || (i!=main_at+1 && !is(&t,i-1,Tok::Semi)) {
                    return Err(bad(i,"context alias limit or invalid statement boundary"));
                }
                aliases.insert(name.into(),slots);
                i+=5; continue;
            }
        }
        let stored = word(x).and_then(|name| aliases.get(name));
        let direct = word(x)==Some(owner);
        if direct || stored.is_some() {
            // Rewriting a member segment or binding identifier into an
            // owner expression would change lexical resolution.
            if i>main_at+1 && (is(&t,i-1,Tok::Dot) || is(&t,i-1,Tok::ColonColon)) {
                return Err(bad(i,"contextual receiver must be an unqualified nominal or local"));
            }
            let (dot, context) = if direct {
                if !is(&t,i+1,Tok::ColonColon) { return Err(bad(i,"contextual method requires explicit binding")); }
                let end=pair(&t,i+2,Tok::LParen,Tok::RParen)?;
                plain(&t[i+3..end],owner,&aliases,x,true)?;
                (end+1,t[i+3..end].to_vec())
            } else {
                (i+1,vec![ident(x,stored.unwrap())])
            };
            if !is(&t,dot,Tok::Dot) || w(&t,dot+1)!=Some(member) || !is(&t,dot+2,Tok::LParen) {
            let mut target=lowered.clone();
            let (dot, context) = if direct {
                if !is(&t,i+1,Tok::ColonColon) { return Err(bad(i,"contextual method requires explicit binding")); }
                let end=pair(&t,i+2,Tok::LParen,Tok::RParen)?;
                let parts = split_context(&t[i+3..end], x)?;
                if parts.len() != schema.len() { return Err(bad(i, "context arity mismatch")); }
                let plan=plan_capture(&schema,parts,x)?;
                if plan.is_named(){
                    let mut order=Vec::new();let mut actual=Vec::new();
                    for (j, _, value) in plan.into_entries() {
                        plain(value,owner,&aliases,x,true)?;
                        if !actual.is_empty(){actual.push(token(x,Tok::Comma));}
                        actual.extend_from_slice(value);order.push(j);
                    }
                    if let Some(name)=variants.get(&order){target=name.clone();}
                    else {
                        if variants.len()>=16{return Err(bad(i,"named invocation specialization budget"));}
                        target=format!("{PREFIX}order_{}",variants.len());
                        // Three prefix tokens, 2 tokens per formal, separators,
                        // optional ordinary-parameter separator, and the body suffix.
                        let extra = 3 + 2 * order.len() + order.len().saturating_sub(1)
                            + usize::from(params_end != params_at + 1) + (body_end - params_at);
                        check_budget(out.len(), variant_tokens.len(), extra, limit, x)?;
                        variant_tokens.push(t[6].clone());
                        variant_tokens.extend([ident(x,&target),token(x,Tok::LParen)]);
                        for (k,j) in order.iter().enumerate(){
                            if k>0{variant_tokens.push(token(x,Tok::Comma));}
                            variant_tokens.extend([ident(x,schema.field(*j).0.name()),ident(x,schema.field(*j).1)]);
                        }
                        if params_end!=params_at+1{variant_tokens.push(token(x,Tok::Comma));}
                        variant_tokens.extend_from_slice(&t[params_at+1..=body_end]);
                        variants.insert(order,target.clone());

                    }
                    (end+1,actual)
                }else{
                    for (_, _, value) in plan.into_entries() { plain(value,owner,&aliases,x,true)?; }
                    (end+1,t[i+3..end].to_vec())
                }
            } else {
                let mut captured = Vec::new();
                for (j, slot) in stored.unwrap().iter().enumerate() {
                    if j > 0 { captured.push(token(x, Tok::Comma)); }
                    captured.push(ident(x,slot));
                }
                (i+1,captured)
            };
            if !is(&t,dot,Tok::Dot) || schema.invoke(owner,w(&t,dot+1).unwrap_or("")).is_err() || !is(&t,dot+2,Tok::LParen) {
                return Err(bad(i,"bound context is only usable through its declared static member"));
            }
            let end=pair(&t,dot+2,Tok::LParen,Tok::RParen)?;
            if end>=main_end { return Err(bad(i,"context call crosses main boundary")); }
            plain(&t[dot+3..end],owner,&aliases,x,false)?;
            out.extend([ident(x,owner),t[dot].clone(),ident(&t[dot+1],&lowered),t[dot+2].clone()]);
            let extra = 2 + context.len() + usize::from(end != dot+3) + (end - dot - 2);
            check_budget(out.len(), variant_tokens.len(), extra, limit, x)?;
            out.extend([ident(&t[dot+1],&target),t[dot+2].clone()]);
            out.extend(context);
            if end!=dot+3 { out.push(token(x,Tok::Comma)); }
            out.extend_from_slice(&t[dot+3..=end]);
            i=end+1; continue;
        }
        if x.tok==Tok::ColonColon { return Err(bad(i,"unsupported contextual specialization")); }
        out.push(x.clone()); i+=1;
    }
    out.extend_from_slice(&t[main_end..]);
    if out.len()>MAX_TOKENS { return Err(bad(0,"contextual lowering token budget exceeded")); }
    Ok(out)
}

        check_budget(out.len(), variant_tokens.len(), 1, limit, x)?;
        out.push(x.clone()); i+=1;
    }
    check_budget(out.len(), variant_tokens.len(), t.len() - main_end, limit, &t[main_end])?;
    out.extend_from_slice(&t[main_end..]);
    out.splice(member_end..member_end,variant_tokens);
    Ok(out)
}

// The common contextual lane admits only operations implemented by both
// native scalar C and Wasm. A type-only test is insufficient: an inline task
// or an unsupported loop can still have int/bool result and locals.
// A strict decreasing call-index rank proves the generated call graph acyclic:
// member precedes specialized wrappers, and all precede main.
fn contextual_scalar(t: &crate::ast::Type) -> bool {
    matches!(t, crate::ast::Type::Int | crate::ast::Type::Bool)
}

fn contextual_expr(e: &crate::check::TE, caller: usize) -> bool {
    use crate::ast::BinOp;
    use crate::check::TExpr;
    if !contextual_scalar(&e.ty) { return false; }
    match &e.e {
        TExpr::I64(_) | TExpr::Bool(_) | TExpr::Local(_) => true,
        TExpr::Neg(a) | TExpr::Not(a) => contextual_expr(a, caller),
        TExpr::Bin(op, a, b) =>
            matches!(op, BinOp::Add | BinOp::Sub | BinOp::Mul | BinOp::Eq |
                BinOp::Ne | BinOp::Lt | BinOp::Le | BinOp::Gt | BinOp::Ge |
                BinOp::And | BinOp::Or)
                && contextual_expr(a, caller) && contextual_expr(b, caller),
        TExpr::Builtin(_, a, b) =>
            contextual_expr(a, caller) && contextual_expr(b, caller),
        TExpr::Ternary(c, a, b) => contextual_expr(c, caller)
            && contextual_expr(a, caller) && contextual_expr(b, caller),
        TExpr::Call(callee, args) => (*callee as usize) < caller
            && args.iter().all(|a| contextual_expr(a, caller)),
        _ => false,
    }
}

fn contextual_stmts(body: &[crate::check::TStmt], caller: usize) -> bool {
    use crate::check::TStmt;
    body.iter().all(|stmt| match stmt {
        TStmt::Set(_, e) | TStmt::Expr(e) | TStmt::Return(Some(e)) =>
            contextual_expr(e, caller),
        TStmt::If(arms, other) => arms.iter().all(|(c, b)|
            contextual_expr(c, caller) && contextual_stmts(b, caller))
            && other.as_ref().map_or(true, |b| contextual_stmts(b, caller)),
        TStmt::Block(b) => contextual_stmts(b, caller),
        TStmt::Unreachable => true,
        _ => false,
    })
}

// Close the profile at checked IR, not merely at the token rewrite. No
// other source-lowering profile may intercept these contextual programs.
pub(crate) fn checked_program(tokens: Vec<Token>) -> Result<crate::check::TProgram, Diagnostic> {
    let pos = tokens[0].pos;
    let tokens = lower(tokens)?;
    // No recursive main entry or exported synthetic helper references.
    if tokens.iter().filter(|t| word(t)==Some("main")).count()!=1 {
        return Err(Diagnostic::new(pos,"E_CONTEXT_PROFILE","recursive main is outside contextual scalar profile"));
    }
    let ast = crate::parser::Parser::new(tokens).parse_program()?;
    let typed = crate::check::check(&ast)?;
    if typed.heap || typed.strings || typed.guest_eh || !typed.data.is_empty()
        || !typed.imports.is_empty() || !typed.actors.is_empty()
        || !typed.generators.is_empty() || !typed.globals.is_empty()
        || typed.funcs.iter().enumerate().any(|(i, f)|
            !contextual_scalar(&f.ret)
            || f.params.iter().chain(f.locals.iter()).any(|t| !contextual_scalar(t))
            || !contextual_stmts(&f.body, i))
    {
        return Err(Diagnostic::new(pos,"E_CONTEXT_PROFILE","contextual scalar IR must be resource-free, synchronous and scalar"));
    }
    Ok(typed)
}

#[cfg(test)]
mod tests {
    use super::*;
    fn program(body: &str) -> String {
        format!("define class Scale as pub static fnc apply::(int factor)(int value) -> int {{ return factor * value; }} end fnc main() -> int {{ {body} }}")
    }
    #[test] fn combined_expansion_budget_exact_boundary() {
        for body in [
            "return Scale::(2, 3).apply(7);",
            "const cap = Scale::(offset=2,factor=3); const alias = cap; return alias.apply(7);",
            "return Scale::(offset=1,factor=2).apply(3) + Scale::(offset=5,factor=4).apply(5) + Scale::(factor=2,offset=2).apply(4);",
            "const cap = Scale::(2,2); return cap.apply(4) + Scale::(offset=1,factor=2).apply(3);",
        ] {
            let tokens = crate::lexer::lex(&multi_program(body)).unwrap();
            let expected = lower(tokens.clone()).unwrap();
            let exact = expected.len();
            let bounded = lower_with_limit(tokens.clone(), exact).unwrap();
            assert_eq!(bounded.into_iter().map(|t| t.tok).collect::<Vec<_>>(),
                expected.into_iter().map(|t| t.tok).collect::<Vec<_>>());
            assert!(lower_with_limit(tokens, exact - 1).is_err(), "{body}");
        }
        let anchor = crate::lexer::lex("42").unwrap().remove(0);
        assert!(check_budget(usize::MAX, 1, 0, usize::MAX, &anchor).is_err());
        assert!(check_budget(5, 6, 1, 11, &anchor).is_err());
        assert!(check_budget(5, 6, 1, 12, &anchor).is_ok());
    }
    #[test] fn ordinary_input_unchanged() {
        let t=crate::lexer::lex("fnc main() -> int { return 7; }").unwrap();
        assert!(!present(&t)); assert_eq!(lower(t.clone()).unwrap().len(),t.len());
    }
    #[test] fn legacy_callable_separator_does_not_activate_context_lowering() {
        let t = crate::lexer::lex("fnc main() -> int :: (42) end").unwrap();
        assert!(!present(&t));
        let original: Vec<_> = t.iter().map(|x| x.tok.clone()).collect();
        let lowered: Vec<_> = lower(t).unwrap().into_iter().map(|x| x.tok).collect();
        assert_eq!(original, lowered);
    }
    #[test] fn stored_capture_and_direct_compile() {
        let src=program("let n = 3; const x = Scale::(n); n = 9; const a = x.apply(4); const b = x.apply(5); return a + b + Scale::(2).apply(7);");
        let bytes=crate::compile(&src).expect("checked contextual guest compilation");
        assert_eq!(&bytes[..4],b"\0asm");
    }
    // This gate executes the actual emitted Wasm, never a host reimplementation.
    // Run explicitly with Node.js installed: cargo test --lib contextual_specialization::tests::guest_capture -- --ignored
    #[test]
    #[ignore = "requires Node.js guest runtime"]
    fn guest_capture() {
        use std::io::Write;
        use std::process::{Command, Stdio};
        for (body, expected) in [
            ("let n = 3; const x = Scale::(n); n = 9; const a = x.apply(4); const b = x.apply(5); return a + b + Scale::(2).apply(7);", "41"),
            ("const x = Scale::(2); const y = Scale::(3); return x.apply(4) + y.apply(4);", "20"),
            ("return Scale::(6).apply(7);", "42"),
            ("let n = 3; const x = Scale::(n + 1); n = 9; return x.apply(n) + Scale::(n - 7).apply(3);", "42"),
        ] {
            let wasm = crate::compile(&program(body)).expect("compile guest");
            let mut child = Command::new("node").args(["-e",
                "const fs=require('fs');const m=new WebAssembly.Module(fs.readFileSync(0));const i=new WebAssembly.Instance(m,{});process.stdout.write(String(i.exports.main()));"])
                .stdin(Stdio::piped()).stdout(Stdio::piped()).spawn().expect("Node.js required");
            child.stdin.take().unwrap().write_all(&wasm).unwrap();
            let result = child.wait_with_output().unwrap();
            assert!(result.status.success(), "guest failed: {body}");
            assert_eq!(String::from_utf8(result.stdout).unwrap(), expected);
        }
    }
    #[test] fn reject_mismatched_context_delimiters_before_rewrite() {
        for body in [
            "return Scale::([2).apply(3);",
            "return Scale::(2]).apply(3);",
            "return Scale::(2).apply([3);",
            "const x = Scale::(2]); return x.apply(3);",
        for (source, expected) in [
            (program("let n = 3; const x = Scale::(n); n = 9; const a = x.apply(4); const b = x.apply(5); return a + b + Scale::(2).apply(7);"), "41"),
            (program("const x = Scale::(2); const y = Scale::(3); return x.apply(4) + y.apply(4);"), "20"),
            (program("return Scale::(6).apply(7);"), "42"),
            (program("const x = Scale::(6); const y = x; const z = y; return z.apply(7);"), "42"),
            (program("let n = 3; const x = Scale::(n + 1); n = 9; return x.apply(n) + Scale::(n - 7).apply(3);"), "42"),
            (multi_program("let n = 3; const x = Scale::(n, n + 1); n = 9; return x.apply(5) + Scale::(2, 1).apply(7);"), "34"),
            (multi_program("const x = Scale::(2, 3); const y = Scale::(4, 5); return x.apply(7) + y.apply(7);"), "50"),
            (multi_program("const x = Scale::(offset=7,factor=5); return x.apply(7);"), "42"),
            (multi_program("return Scale::(offset=7,factor=5).apply(7);"), "42"),
            (multi_program("const cap = Scale::(2,2); return Scale::(offset=1,factor=2).apply(3) + Scale::(offset=5,factor=4).apply(5) + cap.apply(4);"), "42"),
            (multi_program("return 1 + Scale::(offset=7,factor=5).apply(7);"), "43"),
            (multi_program("return Scale::(offset=7,factor=5).apply(7) + 1;"), "43"),
            (multi_program("return Scale::(offset=7,factor=5).apply(7) - Scale::(factor=2,offset=1).apply(5);"), "31"),
            (multi_program("let n = 3; const x = Scale::(offset=n+1,factor=n); set n = 9; return x.apply(5) + Scale::(2,1).apply(7);"), "34"),
        ] {
            let wasm = crate::compile(&source).expect("compile guest");
            let mut child = Command::new("node").args(["-e",
                "const fs=require('fs');const m=new WebAssembly.Module(fs.readFileSync(0));if(WebAssembly.Module.imports(m).length || WebAssembly.Module.exports(m).some(e=>e.kind===\"memory\"))throw Error(\"unexpected scalar context memory or imports\");const i=new WebAssembly.Instance(m,{});process.stdout.write(String(i.exports.main()));"])
                .stdin(Stdio::piped()).stdout(Stdio::piped()).spawn().expect("Node.js required");
            child.stdin.take().unwrap().write_all(&wasm).unwrap();
            let result = child.wait_with_output().unwrap();
            assert!(result.status.success(), "guest failed: {source}");
            assert_eq!(String::from_utf8(result.stdout).unwrap(), expected);
        }
    }
    fn multi_program(body: &str) -> String {
        format!("define class Scale as pub static fnc apply::(int factor, int offset)(int value) -> int {{ return factor * value + offset; }} end fnc main() -> int {{ {body} }}")
    }
    // The existing exact-head workflow builds attoc before executing the
    // ignored guest_capture tests. This lane requires both Node and Clang.
    #[test]
    #[ignore = "requires built native attoc CLI, Node and Clang"]
    fn guest_capture_native_clang() {
        use std::path::PathBuf;
        use std::process::Command;
        let root = PathBuf::from(env!("CARGO_MANIFEST_DIR"));
        let cli = std::env::var_os("ATTOC").map(PathBuf::from)
            .unwrap_or_else(|| root.join("target/debug/attoc"));
        let status = Command::new("node")
            .arg(root.join("tests/contextual_native_clang.mjs"))
            .env("ATTOC", cli).status().expect("Node.js required");
        assert!(status.success(), "native contextual guest verification failed");
    }
    #[test] fn multiple_contexts_compile() {
        let src = multi_program("let n = 3; const x = Scale::(n, n + 1); n = 9; return x.apply(5) + Scale::(2, 1).apply(7);");
        assert!(crate::compile(&src).is_ok());
    }
    #[test] fn multiple_contexts_reject() {
        for body in [
            "const x = Scale::(2); return x.apply(3);",
            "const x = Scale::(2, true); return x.apply(3);",
            "return Scale::(2, 1, 0).apply(3);",
            "return Scale::(2,).apply(3);",
            "return Scale::(,2).apply(3);",
            "const x = Scale::(factor=2, factor=1); return x.apply(3);",
            "const x = Scale::(2,1); set x = 9; return x.apply(3);",
            "set n = 9; return Scale::(2,1).apply(3);",
            "const x = Scale::(offset=2, 1); return x.apply(3);",
            "const x = Scale::(unknown=2, factor=1); return x.apply(3);",
            "return Scale::(offset=2, 1).apply(3);",
            "return Scale::(offset=2, offset=1).apply(3);",
        ] { assert!(crate::compile(&multi_program(body)).is_err(), "{body}"); }
    }
    #[test] fn reject_mismatched_ordinary_arguments_before_rewrite() {
        for body in [
            "return Scale::(2).apply([3);",
            "return Scale::(2).apply(3]);",
            "const x = Scale::(2); return x.apply([3);",
        ] {
            let tokens = crate::lexer::lex(&program(body)).expect("lexical tokens");
            assert!(lower(tokens).is_err(), "{body}");
        }
    }
    #[test] fn contextual_capture_count_is_bounded() {
        let body: String = (0..64).map(|i| format!("const cap{i} = Scale::(2); ")).collect();
        let accepted = program(&format!("{body}return cap63.apply(3);"));
        assert!(lower(crate::lexer::lex(&accepted).unwrap()).is_ok());
        let denied = program(&format!("{body}const extra = Scale::(2); return extra.apply(3);"));
        assert!(lower(crate::lexer::lex(&denied).unwrap()).is_err());
    #[test] fn bounded_context_schema_and_alias_count() {
        let header = (0..8).map(|i| format!("int c{i}")).collect::<Vec<_>>().join(", ");
        let args = (0..8).map(|_| "1").collect::<Vec<_>>().join(", ");
        let src = format!("define class Scale as pub static fnc apply::({header})(int value) -> int {{ return c0 + c7 + value; }} end fnc main() -> int {{ return Scale::({args}).apply(40); }}");
        assert!(crate::compile(&src).is_ok());
        let denied = src.replace(&header, &format!("{header}, int c8")).replace(&args, &format!("{args}, 1"));
        assert!(lower(crate::lexer::lex(&denied).unwrap()).is_err());
        let body: String = (0..64).map(|i| format!("const cap{i} = Scale::(2, 3); ")).collect();
        assert!(lower(crate::lexer::lex(&multi_program(&format!("{body}return cap63.apply(3);"))).unwrap()).is_ok());
        assert!(lower(crate::lexer::lex(&multi_program(&format!("{body}const extra = Scale::(2, 3); return extra.apply(3);"))).unwrap()).is_err());
    }
    #[test] fn immutable_context_aliases() {
        assert!(crate::compile(&program("const x = Scale::(6); const y = x; const z = y; return z.apply(7);")).is_ok());
        for body in [
            "const x = Scale::(6); const y = x; y = 3; return x.apply(7);",
            "const x = Scale::(6); const x = x; return x.apply(7);",
            "const x = Scale::(6); const y = x; return y;",
            "const x = Scale::(6); return x.apply(7); const y = x;",
        ] { assert!(crate::compile(&program(body)).is_err(), "{body}"); }
    }
    #[test] fn contextual_lowering_has_no_synthetic_class() {
        for source in [
            program("const x = Scale::(6); const y = x; return y.apply(7);"),
            multi_program("return Scale::(offset=7,factor=5).apply(7);"),
        ] {
            let tokens = lower(crate::lexer::lex(&source).unwrap()).unwrap();
            assert!(!tokens.iter().any(|t| matches!(word(t), Some("Scale" | "class" | "static"))));
            assert!(tokens.iter().any(|t| word(t) == Some("_atto_context_v1_method")));
            assert!(crate::compile(&source).is_ok());
        }
    }
    #[test] fn reject_context_after_return_and_receiver_scope_escape() {
        for source in [
            program("return 42; const x = Scale::(2);"),
            program("return Scale::(2).apply(3); const x = Scale::(2);"),
            program("return Scale::(2).apply(3);").replace("factor * value", "self.factor"),
            program("return Scale::(2).apply(3);").replace("factor * value", "super.factor"),
        ] {
            assert!(lower(crate::lexer::lex(&source).unwrap()).is_err(), "{source}");
        }
    }
    #[test]
    fn exhaustive_four_node_call_rank_refines_independent_reachability() {
        use crate::ast::Type;
        use crate::check::{TE, TExpr};
        const N: usize = 4;
        let mut admitted = 0;
        let mut dags = 0;
        for mask in 0u32..(1u32 << (N * N)) {
            let mut reach = [0u32; N];
            let mut accepted = true;
            for i in 0..N {
                reach[i] = (mask >> (i * N)) & ((1 << N) - 1);
                for j in 0..N {
                    if reach[i] & (1 << j) != 0 {
                        let edge = TE { e: TExpr::Call(j as u32, vec![]), ty: Type::Int };
                        accepted &= contextual_expr(&edge, i);
                    }
                }
            }
            // Independent transitive-closure oracle (no rank comparison).
            for k in 0..N {
                for i in 0..N {
                    if reach[i] & (1 << k) != 0 {
                        let next = reach[k];
                        reach[i] |= next;
                    }
                }
            }
            let cyclic = (0..N).any(|i| reach[i] & (1 << i) != 0);
            // Complete pointwise oracle for this fixed declaration order:
            // no vertex can reach itself or any later-declared vertex.
            // Counting admitted graphs alone would miss swapped decisions.
            let ranked = (0..N).all(|i| (i..N).all(|j| reach[i] & (1 << j) == 0));
            assert_eq!(accepted, ranked, "rank admission mismatch {mask:#x}");
            if !cyclic { dags += 1; }
            if accepted {
                admitted += 1;
                assert!(!cyclic, "admitted cyclic call graph {mask:#x}");
            }
        }
        assert_eq!(admitted, 64);
        assert_eq!(dags, 543);
    }

    #[test]
    fn checked_ir_profile_rejects_non_common_operations_and_non_decreasing_calls() {
        use crate::ast::{BinOp, Type};
        use crate::check::{TE, TExpr, TStmt};
        let integer = || TE { e: TExpr::I64(1), ty: Type::Int };
        let call = |i| TE { e: TExpr::Call(i, vec![integer()]), ty: Type::Int };
        assert!(contextual_expr(&call(0), 1));
        assert!(!contextual_expr(&call(0), 0));
        assert!(!contextual_expr(&call(2), 1));
        let task = TE { e: TExpr::InlineTask {
            body: vec![], value: Some(Box::new(integer()))
        }, ty: Type::Int };
        let nested = TE { e: TExpr::Bin(BinOp::Add,
            Box::new(integer()), Box::new(task)), ty: Type::Int };
        assert!(!contextual_expr(&nested, 2));
        let div = TE { e: TExpr::Bin(BinOp::Div,
            Box::new(integer()), Box::new(integer())), ty: Type::Int };
        assert!(!contextual_expr(&div, 2));
        let invalid_loop = TStmt::Loop { cond: None, body: vec![TStmt::Break], update: vec![] };
        assert!(!contextual_stmts(&[TStmt::Block(vec![invalid_loop])], 2));
        assert!(contextual_stmts(&[TStmt::Return(Some(call(0)))], 1));
    }

    #[test] fn reject_resourceful_and_recursive_contextual_ir() {
        for source in [
            program("return main();"),
            program("return Scale::(2).apply(3);").replace("factor * value", "main()"),
            program("return Scale::(2).apply(3);").replace("return factor * value;", "print(factor); return factor * value;"),
            program("let s = \"hello\"; return Scale::(2).apply(3);"),
        ] {
            assert!(crate::compile(&source).is_err(), "{source}");
        }
    }
    #[test] fn separate_bindings_compile() {
        assert!(crate::compile(&program("const x = Scale::(2); const y = Scale::(3); return x.apply(4) + y.apply(4);")).is_ok());
    }
    #[test] fn reject_malformed_and_unsupported() {
        for body in [
            "const x = Scale::(1, 2); return x.apply(3);",
            "const x = Scale::(true); return x.apply(3);",
            "return Scale.apply(3);",
            "const x = Scale::(2); return x;",
            "const x = Scale::(2); x = 9; return x.apply(3);",
            "const x = Scale::(2); return x.other(3);",
            "const x = Scale::(2); const x = Scale::(3); return x.apply(3);",
            "let x = 1; const x = Scale::(2); return x.apply(3);",
            "const x = Scale::(2); return x.apply(true);",
            "return Scale::(1, 2).apply(3);",
            "return Scale::(2).apply();",
            "const x = Scale::(2); return _atto_context_v1_slot_0;",
            "const x = Scale::(2); return _atto_context_v1_slot_0_0;",
        ] { assert!(crate::compile(&program(body)).is_err(),"{body}"); }
    }
}
