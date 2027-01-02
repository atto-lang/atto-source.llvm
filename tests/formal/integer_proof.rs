//! Translation validation for `Integer.rem`, `Integer.mod` and `Integer.div_trunc`:
//! reads the LLVM IR of one function, rejects anything but the exact shape it
//! knows, and has Z3 prove that shape right. Trusts LLVM's meaning of `srem` and
//! `sdiv`, and the range of `srem`.
//!
//!   integer_proof check REM_MOD.ll DIVISION.ll   the checker itself: mutants and bad IR
//!   integer_proof prove EMITTED.ll [SYMBOL OP]..  what the compiler emitted
//!   integer_proof smt   INPUT.ll SYMBOL OP        print the queries
//!
//! OP is rem, mod or div.
//!
//! `$Z3` names the solver (default: z3).
use std::collections::HashMap;
use std::io::Write;
use std::process::{Command, Stdio};

const MAX_IR: usize = 262_144;
const MAX_EXPR: usize = 16_384;

#[derive(Clone, Copy, PartialEq)]
enum Op {
    Rem,
    Mod,
    Div,
}

impl Op {
    fn parse(word: &str) -> Res<Op> {
        match word {
            "rem" => Ok(Op::Rem),
            "mod" => Ok(Op::Mod),
            "div" => Ok(Op::Div),
            _ => Err(format!("unknown operation {word}")),
        }
    }

    /// Queries that must be unsat, then reachability checks that must be sat.
    fn queries(self) -> (usize, usize) {
        match self {
            Op::Rem => (4, 3),
            Op::Mod => (6, 3),
            Op::Div => (3, 2),
        }
    }
}

type Res<T> = Result<T, String>;

fn require(ok: bool, what: &str) -> Res<()> {
    if ok { Ok(()) } else { Err(format!("unsupported integer IR: {what}")) }
}

fn is_ident(s: &str) -> bool {
    !s.is_empty() && s.bytes().all(|c| c.is_ascii_alphanumeric() || b"-$._".contains(&c))
}

/// `%name`, without quotes.
fn local(s: &str) -> Res<&str> {
    let name = s.strip_prefix('%').unwrap_or("");
    require(is_ident(name), "local name")?;
    Ok(name)
}

/// Words of an instruction; a comma is a word of its own.
fn words(line: &str) -> Vec<&str> {
    line.split_whitespace()
        .flat_map(|w| match w.strip_suffix(',') {
            Some(head) => vec![head, ","],
            None => vec![w],
        })
        .collect()
}

struct Block<'a> {
    label: &'a str,
    code: Vec<Vec<&'a str>>,
}

struct Function<'a> {
    args: [&'a str; 2],
    blocks: Vec<Block<'a>>,
}

/// Finds `define [internal ]i64 @name(i64 %x, i64 %y) {`, with no attributes.
fn function<'a>(ir: &'a str, name: &str) -> Res<Function<'a>> {
    require(ir.len() <= MAX_IR && is_ident(name), "size or symbol")?;
    let symbol = format!("@{name}(");
    let mut headers = ir.lines().enumerate()
        .filter(|(_, l)| l.starts_with("define ") && l.contains(&symbol));
    let (at, header) = headers.next().ok_or(format!("no function @{name}"))?;
    require(headers.next().is_none(), "symbol defined twice")?;
    let rest = header.strip_prefix("define ").unwrap();
    let args = rest.strip_prefix("internal ").unwrap_or(rest)
        .strip_prefix("i64 ").and_then(|r| r.strip_prefix(&symbol))
        .and_then(|r| r.strip_suffix(") {")).ok_or("unsupported function header")?;
    let args = match words(args)[..] {
        ["i64", a, ",", "i64", b] => [local(a)?, local(b)?],
        _ => return Err("unsupported parameters".into()),
    };
    require(args[0] != args[1], "parameter names")?;

    let mut blocks: Vec<Block> = Vec::new();
    for line in ir.lines().skip(at + 1) {
        if line == "}" {
            return Ok(Function { args, blocks });
        }
        if line.trim().is_empty() {
            continue;
        }
        if !line.starts_with(' ') {
            let (label, comment) = line.split_once(':').ok_or("unsupported line")?;
            require(is_ident(label), "label")?;
            require(comment.is_empty() || comment.trim_start().starts_with("; preds = "), "label line")?;
            require(blocks.iter().all(|b| b.label != label), "label used twice")?;
            blocks.push(Block { label, code: Vec::new() });
            continue;
        }
        // No metadata, comments or quoted names inside a block.
        require(!line.contains(['!', ';', '"']), "instruction text")?;
        blocks.last_mut().ok_or("instruction before the first label")?.code.push(words(line));
    }
    Err("function has no end".into())
}

#[derive(Clone)]
enum Value {
    Int(String),
    Bool(String),
    /// A stack slot and what was stored in it, once.
    Slot(Option<String>),
}

#[derive(Default)]
struct Scope<'a>(HashMap<&'a str, Value>);

impl<'a> Scope<'a> {
    fn define(&mut self, name: &'a str, value: Value) -> Res<()> {
        require(self.0.insert(local(name)?, value).is_none(), "name defined twice")
    }

    fn int(&self, word: &str) -> Res<String> {
        if word.starts_with('%') {
            return match self.0.get(local(word)?) {
                Some(Value::Int(e)) => Ok(e.clone()),
                _ => Err(format!("{word} is not a known i64")),
            };
        }
        // `undef` and `poison` end here too.
        let n: i64 = word.parse().map_err(|_| format!("unsupported constant {word}"))?;
        Ok(format!("(_ bv{} 64)", n as u64))
    }

    fn bool(&self, word: &str) -> Res<String> {
        match self.0.get(local(word)?) {
            Some(Value::Bool(e)) => Ok(e.clone()),
            _ => Err(format!("{word} is not a known i1")),
        }
    }

    fn step(&mut self, code: &[&'a str], entry: bool) -> Res<()> {
        let value = match *code {
            [_, "=", "alloca", "i64", ",", "align", "8"] if entry => Value::Slot(None),
            ["store", "i64", v, ",", "ptr", slot, ",", "align", "4" | "8"] if entry => {
                let stored = self.int(v)?;
                return match self.0.get_mut(local(slot)?) {
                    Some(Value::Slot(held @ None)) => {
                        *held = Some(stored);
                        Ok(())
                    }
                    _ => Err("store to something else than a fresh slot".into()),
                };
            }
            [_, "=", "load", "i64", ",", "ptr", slot, ",", "align", "4" | "8"] if entry => {
                match self.0.get(local(slot)?) {
                    Some(Value::Slot(Some(held))) => Value::Int(held.clone()),
                    _ => return Err("load from something else than a stored slot".into()),
                }
            }
            [_, "=", "icmp", test, "i64", x, ",", y] => {
                let op = match test {
                    "eq" => "=",
                    "slt" => "bvslt",
                    "sgt" => "bvsgt",
                    _ => return Err(format!("unsupported comparison {test}")),
                };
                Value::Bool(expr(op, &[self.int(x)?, self.int(y)?])?)
            }
            [_, "=", op @ ("and" | "or"), "i1", x, ",", y] => {
                Value::Bool(expr(op, &[self.bool(x)?, self.bool(y)?])?)
            }
            [_, "=", "select", "i1", c, ",", "i64", x, ",", "i64", y] => {
                Value::Int(expr("ite", &[self.bool(c)?, self.int(x)?, self.int(y)?])?)
            }
            // Exactly this: `add nsw` and the like can give poison.
            [_, "=", op @ ("add" | "sub"), "i64", x, ",", y] if !entry => {
                Value::Int(expr(if op == "add" { "bvadd" } else { "bvsub" }, &[self.int(x)?, self.int(y)?])?)
            }
            _ => return Err(format!("unsupported instruction: {}", code.join(" "))),
        };
        self.define(code[0], value)
    }
}

fn expr(op: &str, parts: &[String]) -> Res<String> {
    let text = format!("({op} {})", parts.join(" "));
    require(text.len() <= MAX_EXPR, "expression size")?;
    Ok(text)
}

/// The queries for one function, or why its IR is not the shape that they cover.
fn queries(ir: &str, name: &str, op: Op) -> Res<String> {
    let f = function(ir, name)?;
    let trap = |l: &&str| l.starts_with("declare ") && l.contains("@llvm.trap(");
    let declared: Vec<&str> = ir.lines().filter(trap).collect();
    require(declared.len() == 1, "declaration of llvm.trap")?;
    let attributes = declared[0].strip_prefix("declare void @llvm.trap()").ok_or("type of llvm.trap")?;
    require(attributes.is_empty() || attributes.strip_prefix(" #")
        .is_some_and(|n| !n.is_empty() && n.bytes().all(|c| c.is_ascii_digit())), "llvm.trap")?;

    let [entry, left, right] = &f.blocks[..] else { return Err("expected three blocks".into()) };
    let mut scope = Scope::default();
    for (arg, symbol) in f.args.into_iter().zip(["a", "b"]) {
        scope.0.insert(arg, Value::Int(symbol.into()));
    }
    require((1..=32).contains(&entry.code.len()), "entry size")?;
    let (branch, before) = entry.code.split_last().unwrap();
    for code in before {
        scope.step(code, true)?;
    }
    let ["br", "i1", c, ",", "label", yes, ",", "label", no] = branch[..] else {
        return Err("entry does not end in a conditional branch".into());
    };
    let guard = scope.bool(c)?;
    let (bad, good) = match (local(yes)?, local(no)?) {
        (y, n) if y == left.label && n == right.label => (left, right),
        (y, n) if y == right.label && n == left.label => (right, left),
        _ => return Err("branch targets".into()),
    };
    require(bad.code == [vec!["call", "void", "@llvm.trap()"], vec!["unreachable"]], "trap block")?;

    require((2..=24).contains(&good.code.len()), "result block size")?;
    let (last, body) = good.code.split_last().unwrap();
    let opcode = if op == Op::Div { "sdiv" } else { "srem" };
    let mut divided: Option<(&str, String)> = None;
    for code in body {
        match code[..] {
            [name, "=", found, "i64", x, ",", y] if found == opcode => {
                require(divided.is_none() && scope.int(x)? == "a", opcode)?;
                // Read before `r` exists, so the divisor cannot depend on the result.
                divided = Some((name, scope.int(y)?));
                scope.define(name, Value::Int("r".into()))?;
            }
            _ => scope.step(code, false)?,
        }
    }
    let (name, divisor) = divided.ok_or(format!("no {opcode}"))?;
    let ["ret", "i64", result] = last[..] else { return Err("no i64 result".into()) };
    require(op == Op::Mod || result == name, "result is not the quotient or remainder")?;
    if op == Op::Div {
        return Ok(division_queries(&guard, &divisor));
    }
    let output = scope.int(result)?;

    let mut text = format!("(set-logic QF_BV)
(set-option :timeout 10000)
(declare-const a (_ BitVec 64))
(declare-const b (_ BitVec 64))
(declare-const r (_ BitVec 64))
(define-fun z () (_ BitVec 64) (_ bv0 64))
(define-fun one () (_ BitVec 64) (_ bv1 64))
(define-fun negone () (_ BitVec 64) (_ bv18446744073709551615 64))
(define-fun guard () Bool {guard})
(define-fun divisor () (_ BitVec 64) {divisor})
(define-fun output () (_ BitVec 64) {output})
");
    text += "(push) (assert (not (= guard (= b z)))) (check-sat) (pop)
(push) (assert (not guard)) (assert (or (= divisor z) (and (= a (_ bv9223372036854775808 64)) (= divisor negone)))) (check-sat) (pop)
(push) (assert (not guard)) (assert (not (= b negone))) (assert (not (= divisor b))) (check-sat) (pop)
(push) (assert (not guard)) (assert (= b negone)) (assert (not (= divisor one))) (check-sat) (pop)
";
    if op == Op::Mod {
        // In 65 bits, where neither |b| nor the correction can overflow.
        text += "(define-fun bw () (_ BitVec 65) ((_ sign_extend 1) b))
(define-fun rw () (_ BitVec 65) ((_ sign_extend 1) r))
(define-fun zw () (_ BitVec 65) (_ bv0 65))
(define-fun mag () (_ BitVec 65) (ite (bvslt bw zw) (bvneg bw) bw))
(define-fun reference () (_ BitVec 65) (ite (bvslt rw zw) (bvadd rw mag) rw))
(define-fun admitted () Bool (and (not (= b z)) (bvslt rw mag) (bvsgt rw (bvneg mag))))
(push) (assert admitted) (assert (not (= ((_ sign_extend 1) output) reference))) (check-sat) (pop)
(push) (assert admitted) (assert (not (and (bvsge ((_ sign_extend 1) output) zw) (bvslt ((_ sign_extend 1) output) mag)))) (check-sat) (pop)
";
    }
    text += "(push) (assert guard) (check-sat) (pop)
(push) (assert (not guard)) (assert (= b negone)) (check-sat) (pop)
(push) (assert (not guard)) (assert (not (= b negone))) (check-sat) (pop)
";
    Ok(text)
}

/// `sdiv` traps or is undefined for a zero divisor and for the smallest i64 by -1.
fn division_queries(guard: &str, divisor: &str) -> String {
    format!("(set-logic QF_BV)
(set-option :timeout 10000)
(declare-const a (_ BitVec 64))
(declare-const b (_ BitVec 64))
(define-fun invalid ((x (_ BitVec 64)) (y (_ BitVec 64))) Bool (or (= y (_ bv0 64)) (and (= x (_ bv9223372036854775808 64)) (= y (_ bv18446744073709551615 64)))))
(define-fun guard () Bool {guard})
(define-fun divisor () (_ BitVec 64) {divisor})
(push) (assert (not (= guard (invalid a b)))) (check-sat) (pop)
(push) (assert (invalid a divisor)) (check-sat) (pop)
(push) (assert (not guard)) (assert (not (= divisor b))) (check-sat) (pop)
(push) (assert guard) (check-sat) (pop)
(push) (assert (not guard)) (check-sat) (pop)
")
}

/// One answer per query: true for sat. `unknown`, an error or extra output fails.
fn solve(text: &str, op: Op) -> Res<Vec<bool>> {
    let z3 = std::env::var("Z3").unwrap_or("z3".into());
    let mut child = Command::new(&z3).args(["-in", "-smt2", "-T:60"])
        .stdin(Stdio::piped()).stdout(Stdio::piped()).stderr(Stdio::piped())
        .spawn().map_err(|e| format!("{z3}: {e}"))?;
    // Dropped at the end of the statement, which closes the solver's input.
    let sent = child.stdin.take().unwrap().write_all(text.as_bytes());
    let out = child.wait_with_output().map_err(|e| e.to_string())?;
    let said = String::from_utf8_lossy(&out.stdout);
    if sent.is_err() || !out.status.success() || !out.stderr.is_empty() {
        return Err(format!("solver failed: {} {said}", out.status));
    }
    read_answers(&said, op)
}

fn read_answers(said: &str, op: Op) -> Res<Vec<bool>> {
    let answers: Vec<bool> = said.lines().map(|l| match l {
        "sat" => Ok(true),
        "unsat" => Ok(false),
        _ => Err(format!("solver said {l}")),
    }).collect::<Res<_>>()?;
    let (proofs, reachable) = op.queries();
    if answers.len() != proofs + reachable {
        return Err(format!("{} solver answers", answers.len()));
    }
    Ok(answers)
}

fn prove(label: &str, ir: &str, symbol: &str, op: Op) -> Res<()> {
    let answers = solve(&queries(ir, symbol, op).map_err(|e| format!("{label}: {e}"))?, op)?;
    let (n, reachable) = op.queries();
    if answers[..n].contains(&true) || answers[n..].contains(&false) {
        return Err(format!("{label}: proof failed, sat = {answers:?}"));
    }
    println!("PROVED {label}: {n} obligations, {reachable} reachability checks");
    Ok(())
}

fn edit(base: &str, from: &str, to: &str) -> Res<String> {
    if base.contains(from) { Ok(base.replace(from, to)) } else { Err(format!("nothing to edit: {from}")) }
}

/// The reader takes this wrong code, so the solver has to find it out.
fn found(label: &str, ir: &str, symbol: &str, op: Op) -> Res<()> {
    let answers = solve(&queries(ir, symbol, op)?, op)?;
    let n = op.queries().0;
    if !answers[..n].contains(&true) || answers[n..].contains(&false) {
        return Err(format!("wrong {label} was not found: sat = {answers:?}"));
    }
    println!("FOUND wrong {label}");
    Ok(())
}

/// The reader itself has to turn this code down.
fn refused(label: &str, ir: &str, symbol: &str, op: Op) -> Res<()> {
    match queries(ir, symbol, op) {
        Ok(_) => Err(format!("accepted: {label}")),
        Err(why) => {
            println!("REFUSED {label}: {why}");
            Ok(())
        }
    }
}

/// Only a full list of plain answers counts.
fn check_answers() -> Res<()> {
    let good = "unsat\nunsat\nunsat\nsat\nsat\n";
    read_answers(good, Op::Div)?;
    let bad = [
        ("unknown answer", good.replacen("unsat", "unknown", 1)),
        ("solver error", format!("(error \"line 1\")\n{good}")),
        ("missing answer", good.replacen("unsat\n", "", 1)),
        ("extra answer", format!("{good}sat\n")),
        ("no answer", String::new()),
    ];
    for (label, said) in bad {
        match read_answers(&said, Op::Div) {
            Ok(_) => return Err(format!("accepted: {label}")),
            Err(why) => println!("REFUSED {label}: {why}"),
        }
    }
    Ok(())
}

fn check_rem_mod(base: &str) -> Res<()> {
    let cut = base.find("  %neg =").ok_or("no correction in the representative IR")?;
    let rem = format!("{}  ret i64 %rem\n}}\n", &base[..cut]);
    prove("representative mod", base, "modulo", Op::Mod)?;
    prove("representative rem", &rem, "modulo", Op::Rem)?;

    let wrong = [
        ("zero guard", "icmp eq i64 %y, 0", "icmp eq i64 %y, 1"),
        ("replacement of -1", "i64 1, i64 %y", "i64 -1, i64 %y"),
        ("divisor", "i64 1, i64 %y", "i64 1, i64 1"),
        ("correction", "i64 %add, i64 %sub", "i64 %add, i64 %add"),
        ("result", "ret i64 %result", "ret i64 %rem"),
    ];
    for (label, from, to) in wrong {
        found(label, &edit(base, from, to)?, "modulo", Op::Mod)?;
    }

    let bad = [
        ("unsigned", "srem i64", "urem i64"),
        ("wrong numerator", "srem i64 %x", "srem i64 %y"),
        ("poison flag", "add i64 %rem", "add nsw i64 %rem"),
        ("overaligned load", "load i64, ptr %a.slot, align 4", "load i64, ptr %a.slot, align 16"),
        ("volatile load", "load i64, ptr %a.slot", "load volatile i64, ptr %a.slot"),
        ("quoted name", "%rem", "%\"quoted rem\""),
        ("swapped branch", "label %trap, label %ok", "label %ok, label %trap"),
        ("poison operand", "i64 1, i64 %y", "i64 poison, i64 %y"),
        ("constant out of range", "icmp eq i64 %y, 0", "icmp eq i64 %y, 18446744073709551616"),
        ("unknown name", "i64 %add, i64 %sub", "i64 %add, i64 %gone"),
        ("name defined twice", "%sub = sub", "%add = sub"),
        ("i1 as i64", "ret i64 %result", "ret i64 %pos"),
        ("load before store", "  store i64 %a, ptr %a.slot, align 4\n", ""),
        ("second store", "  %x = load", "  store i64 %b, ptr %a.slot, align 4\n  %x = load"),
        ("second srem", "  %neg =", "  %again = srem i64 %x, %safe\n  %neg ="),
        ("other call", "call void @llvm.trap()", "call void @exit()"),
        ("returning trap block", "  unreachable", "  ret i64 0"),
        ("fourth block", "  ret i64 %result\n", "  ret i64 %result\nextra:\n  unreachable\n"),
        ("parameter attribute", "(i64 %a,", "(i64 noundef %a,"),
        ("function attribute", "i64 %b) {", "i64 %b) #0 {"),
        ("metadata", "%sub = sub i64 %rem, %y", "%sub = sub i64 %rem, %y, !x !0"),
        ("no trap declaration", "declare void @llvm.trap()\n", ""),
        ("symbol defined twice", "declare void", "define i64 @modulo(i64 %a, i64 %b) {\n}\ndeclare void"),
        ("no end", "\n}", "\n"),
    ];
    for (label, from, to) in bad {
        refused(label, &edit(base, from, to)?, "modulo", Op::Mod)?;
    }
    refused("mod read as rem", base, "modulo", Op::Rem)?;
    refused("mod read as div", base, "modulo", Op::Div)?;
    refused("wrong symbol", base, "modul", Op::Mod)?;
    println!("REMAINDER_CHECKER_PASS proved=2 wrong_found={} refused={}", wrong.len(), bad.len() + 3);
    Ok(())
}

fn check_division(base: &str) -> Res<()> {
    let right = [
        ("division", base.to_string()),
        ("division, four-byte accesses", edit(&edit(base, "ptr %sa, align 8", "ptr %sa, align 4")?, "ptr %sb, align 8", "ptr %sb, align 4")?),
        ("division, mixed alignment", edit(base, "load i64, ptr %sa, align 8", "load i64, ptr %sa, align 4")?),
        ("division, unnamed parameters", edit(&edit(base, "%a", "%0")?, "%b", "%1")?),
    ];
    for (label, ir) in &right {
        prove(label, ir, "quotient", Op::Div)?;
    }

    let wrong = [
        ("guard without overflow", "%z, %o", "%z, %z"),
        ("replacement divisor", "i64 1, i64 %y", "i64 0, i64 %y"),
        ("divisor", "i64 1, i64 %y", "i64 1, i64 1"),
    ];
    for (label, from, to) in wrong {
        found(label, &edit(base, from, to)?, "quotient", Op::Div)?;
    }

    let bad = [
        ("unsigned", "sdiv", "udiv"),
        ("exact flag", "sdiv i64", "sdiv exact i64"),
        ("wrong numerator", "sdiv i64 %x", "sdiv i64 %y"),
        ("wrong result", "ret i64 %q", "ret i64 %x"),
        ("second sdiv", "  ret i64 %q", "  %again = sdiv i64 %x, %s\n  ret i64 %q"),
        ("swapped branch", "label %trap, label %ok", "label %ok, label %trap"),
        ("overaligned store", "store i64 %a, ptr %sa, align 8", "store i64 %a, ptr %sa, align 16"),
        ("overaligned load", "load i64, ptr %sa, align 8", "load i64, ptr %sa, align 16"),
        ("volatile load", "load i64, ptr %sa", "load volatile i64, ptr %sa"),
        ("quoted predicate", "%z", "%\"icmp eq i64 hidden\""),
        ("quoted division", "%q", "%\"sdiv i64 hidden\""),
        ("calling convention", "define i64", "define fastcc i64"),
        ("result attribute", "define i64", "define noundef i64"),
    ];
    for (label, from, to) in bad {
        refused(label, &edit(base, from, to)?, "quotient", Op::Div)?;
    }
    refused("div read as rem", base, "quotient", Op::Rem)?;
    // Each line doubles the guard.
    let mut wide = String::new();
    let mut guard = "g".to_string();
    for i in 0..19 {
        wide += &format!("  %wide{i} = or i1 %{guard}, %{guard}\n");
        guard = format!("wide{i}");
    }
    let wide = edit(base, "  br i1 %g,", &format!("{wide}  br i1 %{guard},"))?;
    refused("huge expression", &wide, "quotient", Op::Div)?;
    refused("huge input", &format!("{base};{}", "x".repeat(MAX_IR)), "quotient", Op::Div)?;
    println!("DIVISION_CHECKER_PASS proved={} wrong_found={} refused={}", right.len(), wrong.len(), bad.len() + 3);
    Ok(())
}

fn main() -> Res<()> {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let args: Vec<&str> = args.iter().map(String::as_str).collect();
    let read = |path: &str| std::fs::read_to_string(path).map_err(|e| format!("{path}: {e}"));
    match args[..] {
        ["check", rem_mod, division] => {
            check_answers()?;
            check_rem_mod(&read(rem_mod)?)?;
            check_division(&read(division)?)
        }
        ["prove", path, ref functions @ ..] if !functions.is_empty() && functions.len() % 2 == 0 => {
            let ir = read(path)?;
            for function in functions.chunks(2) {
                let [symbol, op] = function else { unreachable!() };
                prove(&format!("emitted {op}"), &ir, symbol, Op::parse(op)?)?;
            }
            println!("COMPILER_EMITTED_IR_PROVED functions={}", functions.len() / 2);
            Ok(())
        }
        ["smt", path, symbol, op] => {
            print!("{}", queries(&read(path)?, symbol, Op::parse(op)?)?);
            Ok(())
        }
        _ => Err("usage: integer_proof check REM_MOD DIVISION | prove FILE [SYMBOL OP].. | smt FILE SYMBOL OP".into()),
    }
}
