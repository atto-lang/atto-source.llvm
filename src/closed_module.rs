//! Closed file-local scalar module lane. No imports, fields, initialization,
//! generics, effects, module values, actor declarations or cross-unit exports.
//! Parse original member bodies with the production parser; resolve only
//! explicit qualified public calls before the normal whole-program checker.
use atto_compiler::ast::{Expr, ExprKind, Func, Program, Stmt, Type};
use atto_compiler::lexer::{Tok, Token};
use atto_compiler::parser::{is_reserved, Parser};
use std::collections::{BTreeMap, BTreeSet};

fn fail(message: &str) -> String {
    format!("E_UNSUPPORTED_NATIVE_MODULE: {message}")
}
fn word(t: &[Token], i: usize, name: &str) -> bool {
    matches!(t.get(i).map(|t| &t.tok), Some(Tok::Ident(v)) if v == name)
}
fn kind(t: &[Token], i: usize, k: Tok) -> bool {
    t.get(i).is_some_and(|t| t.tok == k)
}
fn name(t: &[Token], i: usize) -> Result<String, String> {
    match t.get(i).map(|t| &t.tok) {
        Some(Tok::Ident(n)) if n.len() <= 64 && !n.is_empty()
            && !is_reserved(n)
            && n.as_bytes()[0].is_ascii_alphabetic()
            && n.bytes().all(|b| b.is_ascii_alphanumeric() || b == b'_') => Ok(n.clone()),
        _ => Err(fail("expected bounded ASCII identifier")),
    }
}
pub fn present(t: &[Token]) -> bool {
    word(t, 0, "define") && (word(t, 1, "module") ||
        (word(t, 1, "pub") && word(t, 2, "module")))
}
fn function(t: &[Token], start: usize) -> Result<(Func, bool, usize), String> {
    let public = word(t, start, "pub");
    let first = start + usize::from(public);
    if !word(t, first, "fnc") { return Err(fail("expected scalar fnc")); }
    let declared = name(t, first + 1)?;
    // Only ordinary braced callable headers; never search across another
    // declaration or accept declaration modifiers we cannot preserve.
    let open = (first + 2..t.len()).find(|&i| matches!(t[i].tok,
        Tok::LBrace | Tok::RBrace | Tok::Semi | Tok::Eof))
        .filter(|&i| kind(t, i, Tok::LBrace)).ok_or_else(|| fail("expected braced body"))?;
    let close = (open + 1..t.len()).find(|&i| matches!(t[i].tok, Tok::LBrace | Tok::RBrace | Tok::Eof))
        .filter(|&i| kind(t, i, Tok::RBrace)).ok_or_else(|| fail("nested or unterminated body"))?;
    let mut unit = t[start..=close].to_vec();
    unit.push(Token { tok: Tok::Eof, pos: t[close].pos });
    let mut p = Parser::new(unit).parse_program().map_err(|e| e.to_string())?;
    if p.funcs.len() != 1 || !p.classes.is_empty() || !p.enums.is_empty() ||
        !p.actors.is_empty() || p.actor_interface.is_some() || !p.type_names.is_empty() {
        return Err(fail("not a standalone scalar function"));
    }
    let f = p.funcs.pop().ok_or_else(|| fail("missing function"))?;
    if f.name != declared || f.is_generator || !matches!(f.ret, Type::Int | Type::Bool)
        || f.params.iter().any(|p| !matches!(p.ty, Type::Int | Type::Bool)
            || p.mutable || p.exclusive || p.omittable)
        || !matches!(f.body.as_slice(), [Stmt::Return(Some(_), _)]) {
        return Err(fail("requires one scalar return and ordinary scalar parameters"));
    }
    // Reject suspension/alternate header modifiers even if the legacy AST
    // parser consumes them without retaining a field.
    if t[first..open].iter().any(|x| matches!(&x.tok, Tok::Ident(n) if
        matches!(n.as_str(), "susp" | "suspends" | "async" | "static" | "mut" | "take" | "borrow"))) {
        return Err(fail("unsupported header modifier"));
    }
    Ok((f, public, close + 1))
}
type Exports = BTreeMap<(String, String), String>;
fn module_symbol(module: &str, member: &str) -> String {
    format!("atto_module_{}_{}_{}", module.len(), module, member)
}
fn resolve(e: &mut Expr, params: &BTreeSet<String>, exports: Option<&Exports>, depth: usize) -> Result<(), String> {
    if depth > 128 { return Err(fail("expression depth")); }
    match &mut e.kind {
        ExprKind::Int(_) | ExprKind::Bool(_) => Ok(()),
        ExprKind::Var(n) if params.contains(n) => Ok(()),
        ExprKind::Unary(_, a) => resolve(a, params, exports, depth + 1),
        ExprKind::Binary(_, a, b) => {
            resolve(a, params, exports, depth + 1)?;
            resolve(b, params, exports, depth + 1)
        }
        ExprKind::Ternary(a, b, c) => {
            resolve(a, params, exports, depth + 1)?;
            resolve(b, params, exports, depth + 1)?;
            resolve(c, params, exports, depth + 1)
        }
        ExprKind::MethodCall(receiver, member, args) => {
            let Some(exports) = exports else { return Err(fail("member calls not admitted inside module functions")); };
            let ExprKind::Var(module) = &receiver.kind else { return Err(fail("expected module name")); };
            let target = exports.get(&(module.clone(), member.clone()))
                .ok_or_else(|| fail("unknown or nonpublic module member"))?.clone();
            for arg in args.iter_mut() { resolve(arg, params, Some(exports), depth + 1)?; }
            e.kind = ExprKind::Call(target, std::mem::take(args));
            Ok(())
        }
        _ => Err(fail("expression outside closed scalar profile")),
    }
}
fn resolve_body(f: &mut Func, exports: Option<&Exports>) -> Result<(), String> {
    let params: BTreeSet<_> = f.params.iter().map(|p| p.name.clone()).collect();
    if params.len() != f.params.len() { return Err(fail("duplicate parameter")); }
    match f.body.as_mut_slice() {
        [Stmt::Return(Some(e), _)] => resolve(e, &params, exports, 0),
        _ => Err(fail("expected single return")),
    }
}
pub fn lower(t: &[Token]) -> Result<Program, String> {
    let mut i = 0;
    let mut modules = BTreeSet::new();
    let mut exports = Exports::new();
    let mut p = Program::default();
    while present(&t[i..]) {
        let header = i + 1 + usize::from(word(t, i + 1, "pub"));
        let module = name(t, header + 1)?;
        if matches!(module.as_str(), "core" | "alloc" | "std" | "main" | "stdio")
            || !modules.insert(module.clone()) || modules.len() > 32 || !word(t, header + 2, "as") {
            return Err(fail("invalid or duplicate module header"));
        }
        i = header + 3;
        let mut members = BTreeSet::new();
        while !word(t, i, "end") {
            if p.funcs.len() >= 128 { return Err(fail("member count limit")); }
            let (mut f, public, next) = function(t, i)?;
            if !members.insert(f.name.clone()) { return Err(fail("duplicate member")); }
            resolve_body(&mut f, None)?;
            // Length-delimited namespace encoding is injective. The only
            // admitted root declaration is main; no authored alias can
            // collide with these compiler-generated function names.
            let symbol = module_symbol(&module, &f.name);
            if public { exports.insert((module.clone(), f.name.clone()), symbol.clone()); }
            f.name = symbol;
            p.funcs.push(f);
            i = next;
        }
        i += 1;
    }
    let (mut main, public, next) = function(t, i)?;
    if main.name != "main" || !public || main.ret != Type::Int || !main.params.is_empty() ||
        !kind(t, next, Tok::Eof) || next + 1 != t.len() {
        return Err(fail("requires exactly one public root main(): int"));
    }
    resolve_body(&mut main, Some(&exports))?;
    p.funcs.push(main);
    Ok(p)
}

#[cfg(test)]
mod tests {
    use super::*;
    use atto_compiler::lexer::lex;

    #[test]
    fn reserved_module_names_cannot_enter_lowered_namespace() {
        for name in ["if", "return", "define", "module", "actor", "true", "core", "alloc", "std", "main", "stdio"] {
            let source = format!("define module {name} as pub fnc f(): int {{ return 42; }} end pub fnc main(): int {{ return 42; }}");
            assert!(lower(&lex(&source).unwrap()).is_err(), "{source}");
        }
    }

    #[test]
    fn finite_namespace_refinement_and_visibility() {
        let names = ["A", "A_B", "B", "B_C", "C", "A1", "A_1", "a"];
        let mut inventory = BTreeMap::new();
        for module in names {
            for member in names {
                let symbol = module_symbol(module, member);
                assert_ne!(symbol, "main");
                assert!(inventory.insert(symbol, (module, member)).is_none());
            }
        }
        assert_eq!(inventory.len(), 64);
        let mut comparisons = 0;
        for a in names {
            for b in names {
                if a == b { continue; }
                for public_a in [false, true] {
                    for public_b in [false, true] {
                        let va = if public_a { "pub " } else { "" };
                        let vb = if public_b { "pub " } else { "" };
                        for (target, expected) in [(a, public_a), (b, public_b)] {
                            let source = format!("define module {a} as {va}fnc f(): int {{ return 41; }} end define module {b} as {vb}fnc f(): int {{ return 42; }} end pub fnc main(): int {{ return {target}.f(); }}");
                            let result = lower(&lex(&source).unwrap());
                            assert_eq!(result.is_ok(), expected, "{source}");
                            if let Ok(p) = result {
                                let main = p.funcs.last().unwrap();
                                match &main.body[0] {
                                    Stmt::Return(Some(Expr { kind: ExprKind::Call(name, args), .. }), _) => {
                                        assert_eq!(name, &module_symbol(target, "f"));
                                        assert!(args.is_empty());
                                        assert_eq!(p.funcs.iter().filter(|f| f.name == *name).count(), 1);
                                    }
                                    _ => panic!("not a resolved direct call"),
                                }
                            }
                            comparisons += 1;
                        }
                    }
                }
            }
        }
        assert_eq!(comparisons, 448);
        eprintln!("MODULE_NAMESPACE_MODEL_PASS symbols=64 comparisons={comparisons}");
    }
}
