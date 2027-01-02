//! Direct LLVM IR for checked, nonescaping scalar structs. No C translation.
//! All identifiers in the module are generated from compiler indices.
use crate::ast::{BinOp, Type};
use crate::check::{TExpr, TProgram, TStmt, TE};
use crate::{Diagnostic, Pos};
use std::fmt::Write;

type Result<T> = std::result::Result<T, Diagnostic>;

fn unsupported() -> Diagnostic {
    Diagnostic::new(Pos { line: 1, col: 1 }, "E_NATIVE_STRUCT_UNSUPPORTED",
        "LLVM struct output requires closed checked scalar IR")
}

fn ty(t: Type) -> Result<&'static str> {
    match t {
        Type::Int => Ok("i64"),
        Type::Bool => Ok("i1"),
        Type::Void => Ok("void"),
        _ => Err(unsupported()),
    }
}

#[derive(Default)]
struct Writer {
    ir: String,
    next: usize,
    block: usize,
}

impl Writer {
    fn fresh(&mut self) -> usize {
        self.next += 1;
        self.next
    }

    fn label(&mut self, n: usize) {
        self.block = n;
        writeln!(self.ir, "b{n}:").unwrap();
    }

    fn line(&mut self, text: String) -> Result<()> {
        if self.ir.len() + text.len() + 3 > crate::wasm::MAX_OUTPUT {
            return Err(unsupported());
        }
        writeln!(self.ir, "  {text}").unwrap();
        Ok(())
    }

    fn value(&mut self, op: String) -> Result<String> {
        let v = format!("%v{}", self.fresh());
        self.line(format!("{v} = {op}"))?;
        Ok(v)
    }

    fn checked(&mut self, op: &str, a: &str, b: &str) -> Result<String> {
        let pair = self.value(format!(
            "call {{ i64, i1 }} @llvm.s{op}.with.overflow.i64(i64 {a}, i64 {b})"
        ))?;
        let flag = self.value(format!("extractvalue {{ i64, i1 }} {pair}, 1"))?;
        let ok = self.fresh();
        self.line(format!("br i1 {flag}, label %abort, label %b{ok}"))?;
        self.label(ok);
        self.value(format!("extractvalue {{ i64, i1 }} {pair}, 0"))
    }

    fn expr(&mut self, e: &TE) -> Result<String> {
        let t = ty(e.ty)?;
        match &e.e {
            TExpr::I64(n) => Ok(n.to_string()),
            TExpr::Bool(b) => Ok(b.to_string()),
            TExpr::Local(i) => self.value(format!("load {t}, ptr %l{i}")),
            TExpr::Neg(x) => {
                let v = self.expr(x)?;
                self.checked("sub", "0", &v)
            }
            TExpr::Not(x) => {
                let v = self.expr(x)?;
                self.value(format!("xor i1 {v}, true"))
            }
            TExpr::Ternary(c, a, b) => {
                // Evaluate only the selected arm. Nested checked arithmetic
                // can introduce new predecessor blocks for the phi.
                let cond = self.expr(c)?;
                let (yes, no, done) = (self.fresh(), self.fresh(), self.fresh());
                self.line(format!("br i1 {cond}, label %b{yes}, label %b{no}"))?;
                self.label(yes);
                let left = self.expr(a)?;
                let left_block = self.block;
                self.line(format!("br label %b{done}"))?;
                self.label(no);
                let right = self.expr(b)?;
                let right_block = self.block;
                self.line(format!("br label %b{done}"))?;
                self.label(done);
                self.value(format!(
                    "phi {t} [ {left}, %b{left_block} ], [ {right}, %b{right_block} ]"
                ))
            }
            TExpr::Bin(op, a, b) => {
                let operand = ty(a.ty)?;
                let (x, y) = (self.expr(a)?, self.expr(b)?);
                let instruction = match op {
                    BinOp::Add => return self.checked("add", &x, &y),
                    BinOp::Sub => return self.checked("sub", &x, &y),
                    BinOp::Mul => return self.checked("mul", &x, &y),
                    BinOp::Eq => "icmp eq",
                    BinOp::Ne => "icmp ne",
                    BinOp::Lt => "icmp slt",
                    BinOp::Le => "icmp sle",
                    BinOp::Gt => "icmp sgt",
                    BinOp::Ge => "icmp sge",
                    BinOp::And => "and",
                    BinOp::Or => "or",
                    BinOp::Div | BinOp::DivTrunc => return Err(unsupported()),
                };
                self.value(format!("{instruction} {operand} {x}, {y}"))
            }
            TExpr::Xor(a, b) => {
                let (x, y) = (self.expr(a)?, self.expr(b)?);
                self.value(format!("xor i1 {x}, {y}"))
            }
            TExpr::Call(i, args) => {
                let mut values = Vec::new();
                for arg in args {
                    values.push(format!("{} {}", ty(arg.ty)?, self.expr(arg)?));
                }
                let call = format!("call {t} @f{i}({})", values.join(", "));
                if e.ty == Type::Void {
                    self.line(call)?;
                    Ok(String::new())
                } else {
                    self.value(call)
                }
            }
            _ => Err(unsupported()),
        }
    }

    // A true result means that the current block already has a terminator.
    fn body(&mut self, stmts: &[TStmt]) -> Result<bool> {
        for stmt in stmts {
            match stmt {
                TStmt::InitializeField(i, v, _) | TStmt::Set(i, v) => {
                    let x = self.expr(v)?;
                    self.line(format!("store {} {x}, ptr %l{i}", ty(v.ty)?))?;
                }
                TStmt::Expr(e) => { self.expr(e)?; }
                TStmt::Return(value) => {
                    if let Some(e) = value {
                        let x = self.expr(e)?;
                        self.line(format!("ret {} {x}", ty(e.ty)?))?;
                    } else {
                        self.line("ret void".into())?;
                    }
                    return Ok(true);
                }
                TStmt::If(arms, other) => {
                    let end = self.fresh();
                    for (cond, then) in arms {
                        let flag = self.expr(cond)?;
                        let (yes, no) = (self.fresh(), self.fresh());
                        self.line(format!("br i1 {flag}, label %b{yes}, label %b{no}"))?;
                        self.label(yes);
                        if !self.body(then)? {
                            self.line(format!("br label %b{end}"))?;
                        }
                        self.label(no);
                    }
                    if !self.body(other.as_deref().unwrap_or_default())? {
                        self.line(format!("br label %b{end}"))?;
                    }
                    self.label(end);
                }
                TStmt::Block(b) => {
                    if self.body(b)? { return Ok(true); }
                }
                TStmt::Unreachable => {
                    self.line("br label %abort".into())?;
                    return Ok(true);
                }
                _ => return Err(unsupported()),
            }
        }
        Ok(false)
    }
}

pub(crate) fn emit(p: &TProgram) -> Result<String> {
    if p.heap || p.strings || p.guest_eh || !p.data.is_empty() || !p.actors.is_empty()
        || !p.generators.is_empty() || !p.globals.is_empty() || !p.imports.is_empty()
    {
        return Err(unsupported());
    }
    let main = p.funcs.get(p.main as usize).ok_or_else(unsupported)?;
    if main.ret != Type::Int || !main.params.is_empty() { return Err(unsupported()); }
    let mut w = Writer::default();
    w.ir.push_str("declare void @atto_panic(i32) noreturn\n");
    for op in ["add", "sub", "mul"] {
        writeln!(w.ir, "declare {{ i64, i1 }} @llvm.s{op}.with.overflow.i64(i64, i64)").unwrap();
    }
    for (i, f) in p.funcs.iter().enumerate() {
        let args = f.params.iter().enumerate()
            .map(|(j, t)| Ok(format!("{} %a{j}", ty(*t)?)))
            .collect::<Result<Vec<_>>>()?;
        writeln!(w.ir, "define internal {} @f{i}({}) {{", ty(f.ret)?, args.join(", ")).unwrap();
        w.label(0);
        for (j, slot) in f.params.iter().chain(f.locals.iter()).enumerate() {
            let t = ty(*slot)?;
            if *slot == Type::Void { return Err(unsupported()); }
            w.line(format!("%l{j} = alloca {t}"))?;
            let initial = if j < f.params.len() { format!("%a{j}") } else { "0".into() };
            w.line(format!("store {t} {initial}, ptr %l{j}"))?;
        }
        if !w.body(&f.body)? {
            w.line(if f.ret == Type::Void { "ret void" } else { "br label %abort" }.into())?;
        }
        w.ir.push_str("abort:\n  call void @atto_panic(i32 1)\n  unreachable\n}\n");
    }
    writeln!(w.ir, "define i64 @atto_guest_main() {{\n  %v = call i64 @f{}()\n  ret i64 %v\n}}", p.main).unwrap();
    if w.ir.len() > crate::wasm::MAX_OUTPUT { return Err(unsupported()); }
    Ok(w.ir)
}
